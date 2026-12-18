#include "plugin/desktop/cua/cua_uia_internal.h"

#include <cmath>
#include <vector>

namespace dsh::plugin::cua {

namespace {

// 全部受支持 UIA Pattern 动作及其精确 JSON Schema 定义表
struct ActionSchemaEntry {
  const char* canonical;
  const char* alias;
  const char* description;
  const char* argument_schema_json;
};

constexpr ActionSchemaEntry kUiaActionSchemas[] = {
    {"SetFocus", "focus", "Move keyboard focus to the element.", R"({"type":"null"})"},
    {"Invoke.Invoke", "invoke", "Trigger the element's default click/activate action.", R"({"type":"null"})"},
    {"Toggle.Toggle", "toggle", "Cycle a checkbox or toggle control state.", R"({"type":"null"})"},
    {"Value.SetValue", "setvalue", "Set the element's string value directly.", R"({"type":"string"})"},
    {"ExpandCollapse.Expand", "expand", "Expand a collapsible node, menu, or combo box.", R"({"type":"null"})"},
    {"ExpandCollapse.Collapse", "collapse", "Collapse an expanded node, menu, or combo box.", R"({"type":"null"})"},
    {"SelectionItem.Select", "select", "Select this item exclusively in its container.", R"({"type":"null"})"},
    {"SelectionItem.AddToSelection", "", "Add this item to the current multi-selection.", R"({"type":"null"})"},
    {"SelectionItem.RemoveFromSelection", "", "Remove this item from the current selection.", R"({"type":"null"})"},
    {"ScrollItem.ScrollIntoView", "scrollintoview", "Scroll the element into its parent viewport.", R"({"type":"null"})"},
    {"RangeValue.SetValue", "", "Set a numeric value on a slider, spinner, or progress control.", R"({"type":"number"})"},
    {"Scroll.Scroll", "scroll",
     "Scroll a container horizontally and/or vertically in the background without moving the mouse.",
     R"({"type":"object","properties":{"horizontal":{"type":"string","enum":["none","small_decrement","small_increment","large_decrement","large_increment"]},"vertical":{"type":"string","enum":["none","small_decrement","small_increment","large_decrement","large_increment"]}}})"},
    {"Scroll.SetScrollPercent", "setscrollpercent",
     "Jump a scrollable container to exact horizontal/vertical percentages (0..100, or -1 to leave unchanged).",
     R"({"type":"object","properties":{"horizontal_percent":{"type":"number","minimum":-1,"maximum":100},"vertical_percent":{"type":"number","minimum":-1,"maximum":100}}})"},
    {"Window.Close", "close", "Request the window to close gracefully via WindowPattern.", R"({"type":"null"})"},
    {"Window.SetWindowVisualState", "setwindowvisualstate",
     "Change the window visual state (normal, minimized, maximized).",
     R"({"type":"string","enum":["normal","minimized","maximized"]})"},
    {"Transform.Move", "move", "Move a movable window or element to desktop coordinates (x, y).",
     R"({"type":"object","required":["x","y"],"properties":{"x":{"type":"number"},"y":{"type":"number"}}})"},
    {"Transform.Resize", "resize", "Resize a resizable window or element to (width, height).",
     R"({"type":"object","required":["width","height"],"properties":{"width":{"type":"number","minimum":1},"height":{"type":"number","minimum":1}}})"},
    {"Transform.Rotate", "rotate", "Rotate a rotatable element by degrees.", R"({"type":"number"})"},
};

#ifdef _WIN32

bool cachedPatternAvailable(IUIAutomationElement* el, PROPERTYID prop_id) {
  VARIANT v;
  VariantInit(&v);
  bool avail = false;
  HRESULT hr = el->GetCachedPropertyValue(prop_id, &v);
  if (SUCCEEDED(hr) && v.vt == VT_BOOL) {
    avail = (v.boolVal == VARIANT_TRUE);
    VariantClear(&v);
    return avail;
  }
  VariantClear(&v);
  // 缓存未命中时仅回退单属性查询，避免退化为重型 GetCurrentPattern 实例创建
  VariantInit(&v);
  if (SUCCEEDED(el->GetCurrentPropertyValue(prop_id, &v)) && v.vt == VT_BOOL) {
    avail = (v.boolVal == VARIANT_TRUE);
  }
  VariantClear(&v);
  return avail;
}

bool parseScrollAmount(std::string_view s, ScrollAmount& out) noexcept {
  const std::string low = toLowerAscii(trimAscii(s));
  if (low.empty() || low == "none" || low == "noamount") {
    out = ScrollAmount_NoAmount;
    return true;
  }
  if (low == "small_decrement" || low == "smalldecrement" || low == "up" || low == "left") {
    out = ScrollAmount_SmallDecrement;
    return true;
  }
  if (low == "small_increment" || low == "smallincrement" || low == "down" || low == "right") {
    out = ScrollAmount_SmallIncrement;
    return true;
  }
  if (low == "large_decrement" || low == "largedecrement" || low == "page_up" || low == "pageup") {
    out = ScrollAmount_LargeDecrement;
    return true;
  }
  if (low == "large_increment" || low == "largeincrement" || low == "page_down" || low == "pagedown") {
    out = ScrollAmount_LargeIncrement;
    return true;
  }
  return false;
}

#endif

}  // namespace

Result<nlohmann::json> getUiaActionSchema(std::string_view uia_action) {
  const std::string norm = toLowerAscii(trimAscii(uia_action));
  if (norm.empty()) {
    nlohmann::json all = nlohmann::json::array();
    for (const auto& e : kUiaActionSchemas) {
      all.push_back({{"action", e.canonical},
                     {"description", e.description},
                     {"argument_schema", nlohmann::json::parse(e.argument_schema_json)}});
    }
    return nlohmann::json{{"count", all.size()}, {"actions", std::move(all)}};
  }
  for (const auto& e : kUiaActionSchemas) {
    if (norm == toLowerAscii(e.canonical) || (e.alias[0] != '\0' && norm == e.alias)) {
      return nlohmann::json{{"action", e.canonical},
                            {"description", e.description},
                            {"argument_schema", nlohmann::json::parse(e.argument_schema_json)}};
    }
  }
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED_ACTION",
                     "Unknown UIA action '" + std::string(uia_action) + "'");
}

#ifdef _WIN32
namespace detail {

nlohmann::json listUiaElementActions(IUIAutomationElement* el, std::string_view element_id) {
  nlohmann::json actions = nlohmann::json::array();
  auto add = [&](const char* name, const char* arg_desc) {
    actions.push_back({{"action", name}, {"argument", arg_desc}});
  };
  add("SetFocus", "none");
  if (cachedPatternAvailable(el, UIA_IsInvokePatternAvailablePropertyId)) {
    add("Invoke.Invoke", "none");
  }
  if (cachedPatternAvailable(el, UIA_IsTogglePatternAvailablePropertyId)) {
    add("Toggle.Toggle", "none");
  }
  if (cachedPatternAvailable(el, UIA_IsValuePatternAvailablePropertyId)) {
    add("Value.SetValue", "string");
  }
  if (cachedPatternAvailable(el, UIA_IsExpandCollapsePatternAvailablePropertyId)) {
    add("ExpandCollapse.Expand", "none");
    add("ExpandCollapse.Collapse", "none");
  }
  if (cachedPatternAvailable(el, UIA_IsSelectionItemPatternAvailablePropertyId)) {
    add("SelectionItem.Select", "none");
    add("SelectionItem.AddToSelection", "none");
    add("SelectionItem.RemoveFromSelection", "none");
  }
  if (cachedPatternAvailable(el, UIA_IsScrollItemPatternAvailablePropertyId)) {
    add("ScrollItem.ScrollIntoView", "none");
  }
  if (cachedPatternAvailable(el, UIA_IsRangeValuePatternAvailablePropertyId)) {
    add("RangeValue.SetValue", "number");
  }
  if (cachedPatternAvailable(el, UIA_IsScrollPatternAvailablePropertyId)) {
    add("Scroll.Scroll", "object {horizontal, vertical}");
    add("Scroll.SetScrollPercent", "object {horizontal_percent, vertical_percent}");
  }
  if (cachedPatternAvailable(el, UIA_IsWindowPatternAvailablePropertyId)) {
    add("Window.Close", "none");
    add("Window.SetWindowVisualState", "normal|minimized|maximized");
  }
  if (cachedPatternAvailable(el, UIA_IsTransformPatternAvailablePropertyId)) {
    add("Transform.Move", "object {x, y}");
    add("Transform.Resize", "object {width, height}");
    add("Transform.Rotate", "number");
  }
  if (cachedPatternAvailable(el, UIA_IsTextPatternAvailablePropertyId)) {
    add("Text.SelectText", "use select_text action");
  }
  return nlohmann::json{{"element_id", std::string(element_id)}, {"actions", std::move(actions)}};
}

Result<nlohmann::json> performUiaElementAction(IUIAutomationElement* el,
                                               std::string_view element_id,
                                               std::string_view action,
                                               const nlohmann::json& argument) {
  const std::string act_low = toLowerAscii(trimAscii(action));
  HRESULT hr = E_NOTIMPL;

  if (act_low == "setfocus" || act_low == "focus") {
    hr = el->SetFocus();
  } else if (act_low == "invoke.invoke" || act_low == "invoke") {
    ComPtr<IUIAutomationInvokePattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(pat.put()))) && pat) hr = pat->Invoke();
  } else if (act_low == "toggle.toggle" || act_low == "toggle") {
    ComPtr<IUIAutomationTogglePattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_TogglePatternId, IID_PPV_ARGS(pat.put()))) && pat) hr = pat->Toggle();
  } else if (act_low == "value.setvalue" || act_low == "setvalue") {
    ComPtr<IUIAutomationValuePattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(pat.put()))) && pat) {
      if (!argument.is_string()) {
        return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Value.SetValue requires a string argument");
      }
      BOOL ro = FALSE;
      if (SUCCEEDED(pat->get_CurrentIsReadOnly(&ro)) && ro) {
        return Error::make(ErrorDomain::Tool, "READ_ONLY", "Target element ValuePattern is read-only");
      }
      ScopedBstr v(argument.get_ref<const std::string&>());
      hr = pat->SetValue(v.v);
    }
  } else if (act_low == "expandcollapse.expand" || act_low == "expand") {
    ComPtr<IUIAutomationExpandCollapsePattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ExpandCollapsePatternId, IID_PPV_ARGS(pat.put()))) && pat) {
      hr = pat->Expand();
    }
  } else if (act_low == "expandcollapse.collapse" || act_low == "collapse") {
    ComPtr<IUIAutomationExpandCollapsePattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ExpandCollapsePatternId, IID_PPV_ARGS(pat.put()))) && pat) {
      hr = pat->Collapse();
    }
  } else if (act_low == "selectionitem.select" || act_low == "select") {
    ComPtr<IUIAutomationSelectionItemPattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_SelectionItemPatternId, IID_PPV_ARGS(pat.put()))) && pat) {
      hr = pat->Select();
    }
  } else if (act_low == "selectionitem.addtoselection") {
    ComPtr<IUIAutomationSelectionItemPattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_SelectionItemPatternId, IID_PPV_ARGS(pat.put()))) && pat) {
      hr = pat->AddToSelection();
    }
  } else if (act_low == "selectionitem.removefromselection") {
    ComPtr<IUIAutomationSelectionItemPattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_SelectionItemPatternId, IID_PPV_ARGS(pat.put()))) && pat) {
      hr = pat->RemoveFromSelection();
    }
  } else if (act_low == "scrollitem.scrollintoview" || act_low == "scrollintoview") {
    ComPtr<IUIAutomationScrollItemPattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ScrollItemPatternId, IID_PPV_ARGS(pat.put()))) && pat) {
      hr = pat->ScrollIntoView();
    }
  } else if (act_low == "rangevalue.setvalue") {
    ComPtr<IUIAutomationRangeValuePattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_RangeValuePatternId, IID_PPV_ARGS(pat.put()))) && pat) {
      if (!argument.is_number()) {
        return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "RangeValue.SetValue requires a numeric argument");
      }
      hr = pat->SetValue(argument.get<double>());
    }
  } else if (act_low == "scroll.scroll" || act_low == "scroll") {
    ComPtr<IUIAutomationScrollPattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ScrollPatternId, IID_PPV_ARGS(pat.put()))) && pat) {
      ScrollAmount h_amt = ScrollAmount_NoAmount;
      ScrollAmount v_amt = ScrollAmount_NoAmount;
      if (argument.is_object()) {
        const auto readStr = [&](const char* key) -> std::optional<std::string> {
          auto it = argument.find(key);
          if (it == argument.end()) return std::string{};
          if (!it->is_string()) return std::nullopt;
          return it->get<std::string>();
        };
        const auto hs = readStr("horizontal");
        const auto vs = readStr("vertical");
        if (!hs || !vs || !parseScrollAmount(*hs, h_amt) || !parseScrollAmount(*vs, v_amt)) {
          return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT",
                             "Scroll.Scroll horizontal/vertical must be none, small_decrement, small_increment, large_decrement, or large_increment");
        }
      } else if (argument.is_string()) {
        if (!parseScrollAmount(argument.get<std::string>(), v_amt)) {
          return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Invalid Scroll.Scroll direction");
        }
      } else if (!argument.is_null()) {
        return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT",
                           "Scroll.Scroll requires string direction or object {horizontal, vertical}");
      }
      hr = pat->Scroll(h_amt, v_amt);
    }
  } else if (act_low == "scroll.setscrollpercent" || act_low == "setscrollpercent") {
    ComPtr<IUIAutomationScrollPattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ScrollPatternId, IID_PPV_ARGS(pat.put()))) && pat) {
      if (!argument.is_object()) {
        return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT",
                           "Scroll.SetScrollPercent requires object {horizontal_percent, vertical_percent}");
      }
      const double hp = argument.contains("horizontal_percent") && argument["horizontal_percent"].is_number()
                            ? argument["horizontal_percent"].get<double>()
                            : static_cast<double>(UIA_ScrollPatternNoScroll);
      const double vp = argument.contains("vertical_percent") && argument["vertical_percent"].is_number()
                            ? argument["vertical_percent"].get<double>()
                            : static_cast<double>(UIA_ScrollPatternNoScroll);
      hr = pat->SetScrollPercent(hp, vp);
    }
  } else if (act_low == "window.close" || act_low == "close") {
    ComPtr<IUIAutomationWindowPattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_WindowPatternId, IID_PPV_ARGS(pat.put()))) && pat) {
      hr = pat->Close();
    }
  } else if (act_low == "window.setwindowvisualstate" || act_low == "setwindowvisualstate") {
    ComPtr<IUIAutomationWindowPattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_WindowPatternId, IID_PPV_ARGS(pat.put()))) && pat) {
      std::string raw;
      if (argument.is_string()) {
        raw = argument.get<std::string>();
      } else if (argument.is_object()) {
        if (auto it = argument.find("state"); it != argument.end() && it->is_string()) {
          raw = it->get<std::string>();
        }
      }
      const std::string st = toLowerAscii(trimAscii(raw));
      WindowVisualState vstate = WindowVisualState_Normal;
      if (st == "normal") vstate = WindowVisualState_Normal;
      else if (st == "minimized" || st == "minimize") vstate = WindowVisualState_Minimized;
      else if (st == "maximized" || st == "maximize") vstate = WindowVisualState_Maximized;
      else {
        return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT",
                           "Window.SetWindowVisualState requires 'normal', 'minimized', or 'maximized'");
      }
      hr = pat->SetWindowVisualState(vstate);
    }
  } else if (act_low == "transform.move" || act_low == "move") {
    ComPtr<IUIAutomationTransformPattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_TransformPatternId, IID_PPV_ARGS(pat.put()))) && pat) {
      if (!argument.is_object() || !argument.contains("x") || !argument.contains("y") ||
          !argument["x"].is_number() || !argument["y"].is_number()) {
        return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Transform.Move requires object {x, y}");
      }
      hr = pat->Move(argument["x"].get<double>(), argument["y"].get<double>());
    }
  } else if (act_low == "transform.resize" || act_low == "resize") {
    ComPtr<IUIAutomationTransformPattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_TransformPatternId, IID_PPV_ARGS(pat.put()))) && pat) {
      if (!argument.is_object() || !argument.contains("width") || !argument.contains("height") ||
          !argument["width"].is_number() || !argument["height"].is_number()) {
        return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Transform.Resize requires object {width, height}");
      }
      const double w = argument["width"].get<double>();
      const double h = argument["height"].get<double>();
      if (w < 1.0 || h < 1.0) {
        return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Transform.Resize width and height must be >= 1");
      }
      hr = pat->Resize(w, h);
    }
  } else if (act_low == "transform.rotate" || act_low == "rotate") {
    ComPtr<IUIAutomationTransformPattern> pat;
    if (SUCCEEDED(el->GetCurrentPatternAs(UIA_TransformPatternId, IID_PPV_ARGS(pat.put()))) && pat) {
      double deg = 0.0;
      if (argument.is_number()) deg = argument.get<double>();
      else if (argument.is_object() && argument.contains("degrees") && argument["degrees"].is_number()) {
        deg = argument["degrees"].get<double>();
      } else {
        return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Transform.Rotate requires numeric degrees");
      }
      hr = pat->Rotate(deg);
    }
  } else {
    return Error::make(ErrorDomain::Tool, "UNSUPPORTED_ACTION",
                       "Unsupported UIA action '" + std::string(action) + "' (call list_actions first)");
  }

  if (FAILED(hr)) {
    return Error::make(ErrorDomain::Tool, "UIA_ACTION_FAILED",
                       "UIA action '" + std::string(action) + "' failed (HRESULT=" +
                           std::to_string(static_cast<long>(hr)) + ")");
  }
  return nlohmann::json{{"dispatched", true}, {"element_id", std::string(element_id)}, {"action", std::string(action)}};
}

Result<nlohmann::json> selectUiaElementText(IUIAutomationElement* el,
                                            std::string_view element_id,
                                            std::string_view text,
                                            std::string_view selection_type,
                                            std::string_view prefix,
                                            std::string_view suffix) {
  const std::string stype = toLowerAscii(selection_type.empty() ? "text" : selection_type);
  if (text.empty()) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "text is required for select_text");
  }
  // 禁止对密码框执行 FindText，防止借 TEXT_NOT_FOUND 逐字侧信道探测密码内容
  BOOL is_password = FALSE;
  if (SUCCEEDED(el->get_CurrentIsPassword(&is_password)) && is_password) {
    return Error::make(ErrorDomain::Sandbox, "PERMISSION_DENIED",
                       "Cannot read or select text inside a password field");
  }
  ComPtr<IUIAutomationTextPattern> pat;
  if (FAILED(el->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(pat.put()))) || !pat) {
    return Error::make(ErrorDomain::Tool, "UNSUPPORTED_ACTION", "Element does not support TextPattern");
  }
  SupportedTextSelection supported_sel = SupportedTextSelection_None;
  if (SUCCEEDED(pat->get_SupportedTextSelection(&supported_sel)) &&
      supported_sel == SupportedTextSelection_None) {
    return Error::make(ErrorDomain::Tool, "UNSUPPORTED_ACTION", "Element does not support text selection");
  }
  ComPtr<IUIAutomationTextRange> doc_range;
  if (FAILED(pat->get_DocumentRange(doc_range.put())) || !doc_range) {
    return Error::make(ErrorDomain::Tool, "UIA_ACTION_FAILED", "Failed to read TextPattern DocumentRange");
  }

  ComPtr<IUIAutomationTextRange> found;
  if (!prefix.empty() || !suffix.empty()) {
    // 使用 prefix + text + suffix 精确定位目标片段，再用子区间首尾裁剪剥离前后缀，避免同名重复词歧义
    std::string combined;
    combined.reserve(prefix.size() + text.size() + suffix.size());
    combined.append(prefix);
    combined.append(text);
    combined.append(suffix);
    ScopedBstr full_q(combined);
    if (FAILED(doc_range->FindText(full_q.v, FALSE, FALSE, found.put())) || !found) {
      return Error::make(ErrorDomain::Tool, "TEXT_NOT_FOUND",
                         "Text with requested prefix/suffix context not found in target element");
    }
    if (!prefix.empty()) {
      ScopedBstr pfx_q(prefix);
      ComPtr<IUIAutomationTextRange> pfx_range;
      if (SUCCEEDED(found->FindText(pfx_q.v, FALSE, FALSE, pfx_range.put())) && pfx_range) {
        found->MoveEndpointByRange(TextPatternRangeEndpoint_Start, pfx_range.p, TextPatternRangeEndpoint_End);
      }
    }
    if (!suffix.empty()) {
      ScopedBstr sfx_q(suffix);
      ComPtr<IUIAutomationTextRange> sfx_range;
      if (SUCCEEDED(found->FindText(sfx_q.v, TRUE, FALSE, sfx_range.put())) && sfx_range) {
        found->MoveEndpointByRange(TextPatternRangeEndpoint_End, sfx_range.p, TextPatternRangeEndpoint_Start);
      }
    }
  } else {
    ScopedBstr query(text);
    if (FAILED(doc_range->FindText(query.v, FALSE, FALSE, found.put())) || !found) {
      return Error::make(ErrorDomain::Tool, "TEXT_NOT_FOUND", "Text not found in target element");
    }
  }

  if (stype == "cursor_before") {
    found->MoveEndpointByRange(TextPatternRangeEndpoint_End, found.p, TextPatternRangeEndpoint_Start);
  } else if (stype == "cursor_after") {
    found->MoveEndpointByRange(TextPatternRangeEndpoint_Start, found.p, TextPatternRangeEndpoint_End);
  }
  // 不调用 el->SetFocus() 避免跨进程抢占前台窗口，直接选区并严格校验控件是否保留目标选区
  const HRESULT hr = found->Select();
  if (FAILED(hr)) {
    return Error::make(ErrorDomain::Tool, "UIA_ACTION_FAILED",
                       "TextRange.Select failed (HRESULT=" + std::to_string(static_cast<long>(hr)) + ")");
  }
  bool retained = false;
  ComPtr<IUIAutomationTextRangeArray> actual_sel;
  if (SUCCEEDED(pat->GetSelection(actual_sel.put())) && actual_sel) {
    int sel_len = 0;
    if (SUCCEEDED(actual_sel->get_Length(&sel_len)) && sel_len == 1) {
      ComPtr<IUIAutomationTextRange> cur_range;
      if (SUCCEEDED(actual_sel->GetElement(0, cur_range.put())) && cur_range) {
        int cmp_start = 1;
        int cmp_end = 1;
        if (SUCCEEDED(cur_range->CompareEndpoints(
                TextPatternRangeEndpoint_Start, found.p, TextPatternRangeEndpoint_Start, &cmp_start)) &&
            SUCCEEDED(cur_range->CompareEndpoints(
                TextPatternRangeEndpoint_End, found.p, TextPatternRangeEndpoint_End, &cmp_end))) {
          retained = (cmp_start == 0 && cmp_end == 0);
        }
      }
    }
  }
  if (!retained) {
    return Error::make(ErrorDomain::Tool, "SELECTION_CHANGED",
                       "Target element did not retain the requested text selection; read fresh state");
  }
  return nlohmann::json{{"dispatched", true}, {"element_id", std::string(element_id)}, {"selection_type", stype}};
}

}  // namespace detail
#endif

}  // namespace dsh::plugin::cua
