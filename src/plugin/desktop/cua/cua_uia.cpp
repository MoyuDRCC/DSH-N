#include "plugin/desktop/cua/cua_types.h"

#include "base/utf.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <objbase.h>
#  include <oleauto.h>
#  include <uiautomation.h>
#endif

namespace dsh::plugin::cua {

#ifdef _WIN32

namespace {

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

std::string cleanOneLine(std::string_view raw, size_t cap = 120) {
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
    if (out.size() >= cap) break;
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

const char* controlTypeName(CONTROLTYPEID ct) noexcept {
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

bool hasPattern(IUIAutomationElement* el, PATTERNID pid) {
  ComPtr<IUnknown> unk;
  return SUCCEEDED(el->GetCurrentPattern(pid, unk.put())) && unk;
}

}  // namespace

struct CuaUiaEngine::Impl {
  struct Snapshot {
    std::string id;
    std::string window_id;
    uintptr_t hwnd_val = 0;
    std::unordered_map<std::string, ComPtr<IUIAutomationElement>> elements;
  };

  std::mutex q_mu;
  std::condition_variable q_cv;
  std::deque<std::function<void()>> queue;
  bool stopping = false;
  std::thread worker;

  // 仅在 MTA 工作线程内访问
  ComPtr<IUIAutomation> uia;
  ComPtr<IUIAutomationTreeWalker> walker;
  ComPtr<IUIAutomationCacheRequest> cache_req;
  std::unordered_map<std::string, std::deque<Snapshot>> session_snaps;
  uint64_t next_snap_seq = 1;

  // 轻量级快照窗口句柄索引（每会话最多 4 条，供非 MTA 线程 O(1) 续期边框）
  mutable std::mutex snap_hwnd_mu;
  std::unordered_map<std::string, std::deque<std::pair<std::string, uintptr_t>>> snap_hwnds;

  Impl() {
    worker = std::thread([this]() { runMtaLoop(); });
  }

  ~Impl() {
    {
      std::scoped_lock lk(q_mu);
      stopping = true;
    }
    q_cv.notify_all();
    if (worker.joinable()) worker.join();
  }

  void initComOnMta() {
    if (uia) return;
    HRESULT hr = CoCreateInstance(CLSID_CUIAutomation8, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.put()));
    if (FAILED(hr) || !uia) {
      hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(uia.put()));
    }
    if (!uia) return;
    // 为 UIA 设置连接/事务超时，防止目标窗口假死拖垮整个 MTA 工作线程
    ComPtr<IUIAutomation2> uia2;
    if (SUCCEEDED(uia->QueryInterface(IID_PPV_ARGS(uia2.put()))) && uia2) {
      uia2->put_ConnectionTimeout(2000);
      uia2->put_TransactionTimeout(5000);
    }
    uia->get_ControlViewWalker(walker.put());
    if (SUCCEEDED(uia->CreateCacheRequest(cache_req.put())) && cache_req) {
      cache_req->AddProperty(UIA_NamePropertyId);
      cache_req->AddProperty(UIA_ControlTypePropertyId);
      cache_req->AddProperty(UIA_AutomationIdPropertyId);
      cache_req->AddProperty(UIA_IsEnabledPropertyId);
      cache_req->AddProperty(UIA_IsOffscreenPropertyId);
      cache_req->AddProperty(UIA_BoundingRectanglePropertyId);
      cache_req->AddProperty(UIA_ValueValuePropertyId);
      cache_req->AddProperty(UIA_ToggleToggleStatePropertyId);
      cache_req->AddProperty(UIA_SelectionItemIsSelectedPropertyId);
      cache_req->AddProperty(UIA_ExpandCollapseExpandCollapseStatePropertyId);
      cache_req->put_TreeScope(TreeScope_Element);
    }
  }

  void runMtaLoop() {
    const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool owned = (co_hr == S_OK || co_hr == S_FALSE);
    for (;;) {
      std::function<void()> task;
      {
        std::unique_lock lk(q_mu);
        q_cv.wait(lk, [&]() { return stopping || !queue.empty(); });
        if (stopping && queue.empty()) break;
        task = std::move(queue.front());
        queue.pop_front();
      }
      if (task) task();
    }
    session_snaps.clear();
    cache_req.reset();
    walker.reset();
    uia.reset();
    if (owned) CoUninitialize();
  }

  template <typename Fn>
  auto runOnMta(Fn&& fn) -> decltype(fn()) {
    using Ret = decltype(fn());
    auto prom = std::make_shared<std::promise<Ret>>();
    auto fut = prom->get_future();
    {
      std::scoped_lock lk(q_mu);
      if (stopping) {
        if constexpr (!std::is_void_v<Ret>) {
          return Error::make(ErrorDomain::Cancelled, "CANCELLED", "UIA engine shutting down");
        } else {
          return;
        }
      }
      queue.push_back([this, prom, f = std::forward<Fn>(fn)]() mutable {
        initComOnMta();
        if constexpr (std::is_void_v<Ret>) {
          f();
          prom->set_value();
        } else {
          prom->set_value(f());
        }
      });
    }
    q_cv.notify_one();
    if constexpr (!std::is_void_v<Ret>) {
      // 有界等待 MTA 线程执行结果，防止目标窗口 COM 消息泵卡死拖垮调用方
      if (fut.wait_for(std::chrono::seconds(15)) != std::future_status::ready) {
        return Error::make(ErrorDomain::Tool, "UIA_TIMEOUT",
                           "UI Automation call timed out waiting on target window");
      }
      return fut.get();
    } else {
      (void)fut.wait_for(std::chrono::seconds(15));
    }
  }

  Result<ComPtr<IUIAutomationElement>> findElementOnMta(std::string_view session_id,
                                                        std::string_view snapshot_id,
                                                        std::string_view element_id,
                                                        uintptr_t* out_hwnd = nullptr) {
    auto sit = session_snaps.find(std::string(session_id));
    if (sit == session_snaps.end() || sit->second.empty()) {
      return Error::make(ErrorDomain::Tool, "STALE_SNAPSHOT",
                         "No UIA snapshot found for this session; call get_state first");
    }
    for (auto it = sit->second.rbegin(); it != sit->second.rend(); ++it) {
      if (!snapshot_id.empty() && it->id != snapshot_id) continue;
      auto eit = it->elements.find(std::string(element_id));
      if (eit != it->elements.end() && eit->second) {
        // 验证元素依然存活（未从 UI 树卸载）
        RECT rc{};
        if (FAILED(eit->second->get_CurrentBoundingRectangle(&rc))) {
          return Error::make(ErrorDomain::Tool, "STALE_SNAPSHOT",
                             "Target UIA element is no longer valid; call get_state to refresh");
        }
        if (out_hwnd) *out_hwnd = it->hwnd_val;
        return eit->second;
      }
      if (!snapshot_id.empty()) {
        return Error::make(ErrorDomain::Tool, "ELEMENT_NOT_FOUND",
                           "Element '" + std::string(element_id) + "' not found in snapshot " + std::string(snapshot_id));
      }
    }
    return Error::make(ErrorDomain::Tool, "STALE_SNAPSHOT",
                       "Snapshot expired or element not found; call get_state to refresh");
  }
};

CuaUiaEngine::CuaUiaEngine() : impl_(std::make_unique<Impl>()) {}
CuaUiaEngine::~CuaUiaEngine() = default;

Result<CuaUiaStateResult> CuaUiaEngine::getState(std::string_view session_id,
                                                 const CuaWindowInfo& win,
                                                 bool details,
                                                 int max_elements,
                                                 int max_depth,
                                                 int64_t timeout_ms,
                                                 std::stop_token stop) {
  const std::string sid(session_id);
  const int eff_max_el = std::clamp(max_elements, 50, 5000);
  const int eff_max_depth = std::clamp(max_depth, 2, 50);
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(std::clamp<int64_t>(timeout_ms, 1000, 60'000));

  return impl_->runOnMta([&]() -> Result<CuaUiaStateResult> {
    if (!impl_->uia || !impl_->walker) {
      return Error::make(ErrorDomain::Internal, "UIA_UNAVAILABLE", "Failed to initialize Windows UI Automation");
    }
    HWND hwnd = reinterpret_cast<HWND>(win.hwnd_val);
    if (!IsWindow(hwnd)) return Error::make(ErrorDomain::Tool, "WINDOW_NOT_FOUND", "Window no longer exists");

    ComPtr<IUIAutomationElement> root;
    HRESULT hr = impl_->cache_req
                     ? impl_->uia->ElementFromHandleBuildCache(hwnd, impl_->cache_req.p, root.put())
                     : impl_->uia->ElementFromHandle(hwnd, root.put());
    if (FAILED(hr) || !root) {
      return Error::make(ErrorDomain::Tool, "STALE_SNAPSHOT",
                         "Target window UIA root disappeared before reading (HRESULT=" +
                             std::to_string(static_cast<long>(hr)) + ")");
    }

    Impl::Snapshot snap;
    snap.id = "snap-" + std::to_string(impl_->next_snap_seq++);
    snap.window_id = win.window_id;
    snap.hwnd_val = win.hwnd_val;

    std::ostringstream ss;
    int count = 0;
    int visited = 0;
    bool truncated = false;
    bool has_unreadable = false;
    bool cancelled = false;

    std::function<void(IUIAutomationElement*, int)> walk = [&](IUIAutomationElement* el, int depth) {
      if (!el || truncated || cancelled || depth > eff_max_depth) return;
      if ((++visited & 31) == 0) {
        if (stop.stop_requested()) { cancelled = true; return; }
        if (std::chrono::steady_clock::now() >= deadline) { truncated = true; return; }
      }
      if (count >= eff_max_el) { truncated = true; return; }

      CONTROLTYPEID ct = 0;
      if (FAILED(el->get_CachedControlType(&ct))) {
        // 后代节点在读取期间消失：返回部分树并输出无 ID 占位标记，不抛出 STALE_SNAPSHOT
        has_unreadable = true;
        for (int i = 0; i < depth; ++i) ss << "  ";
        ss << "[One child could not be read.]\n";
        return;
      }

      BOOL offscreen = FALSE;
      el->get_CachedIsOffscreen(&offscreen);
      if (offscreen && depth > 0) return;

      ScopedBstr name_b;
      el->get_CachedName(&name_b.v);
      const std::string name = cleanOneLine(name_b.toUtf8(), 100);

      BOOL enabled = TRUE;
      el->get_CachedIsEnabled(&enabled);

      const std::string eid = "e" + std::to_string(++count);
      snap.elements.emplace(eid, ComPtr<IUIAutomationElement>(el));

      for (int i = 0; i < depth; ++i) ss << "  ";
      ss << "[" << eid << "] " << controlTypeName(ct);
      if (!name.empty()) ss << " \"" << name << "\"";

      // 读取常见控件值、勾选与展开状态
      VARIANT val_var;
      VariantInit(&val_var);
      if (SUCCEEDED(el->GetCachedPropertyValue(UIA_ValueValuePropertyId, &val_var)) &&
          val_var.vt == VT_BSTR && val_var.bstrVal && *val_var.bstrVal) {
        const std::string v = cleanOneLine(utf::wideToUtf8(val_var.bstrVal), 80);
        if (!v.empty() && v != name) ss << " value=\"" << v << "\"";
      }
      VariantClear(&val_var);

      VARIANT tog_var;
      VariantInit(&tog_var);
      if (SUCCEEDED(el->GetCachedPropertyValue(UIA_ToggleToggleStatePropertyId, &tog_var)) && tog_var.vt == VT_I4) {
        if (tog_var.lVal == ToggleState_On) ss << " checked";
        else if (tog_var.lVal == ToggleState_Off) ss << " unchecked";
        else if (tog_var.lVal == ToggleState_Indeterminate) ss << " indeterminate";
      }
      VariantClear(&tog_var);

      VARIANT sel_var;
      VariantInit(&sel_var);
      if (SUCCEEDED(el->GetCachedPropertyValue(UIA_SelectionItemIsSelectedPropertyId, &sel_var)) &&
          sel_var.vt == VT_BOOL && sel_var.boolVal == VARIANT_TRUE) {
        ss << " selected";
      }
      VariantClear(&sel_var);

      if (!enabled) ss << " disabled";

      if (details) {
        ScopedBstr aid_b;
        el->get_CachedAutomationId(&aid_b.v);
        const std::string aid = cleanOneLine(aid_b.toUtf8(), 60);
        if (!aid.empty()) ss << " id=\"" << aid << "\"";
        RECT rc{};
        if (SUCCEEDED(el->get_CachedBoundingRectangle(&rc)) && rc.right > rc.left && rc.bottom > rc.top) {
          ss << " rect=[" << (rc.left - win.left) << "," << (rc.top - win.top) << ","
             << (rc.right - rc.left) << "x" << (rc.bottom - rc.top) << "]";
        }
      }
      ss << "\n";

      ComPtr<IUIAutomationElement> child;
      HRESULT chr = impl_->cache_req
                        ? impl_->walker->GetFirstChildElementBuildCache(el, impl_->cache_req.p, child.put())
                        : impl_->walker->GetFirstChildElement(el, child.put());
      if (FAILED(chr)) {
        has_unreadable = true;
        for (int i = 0; i <= depth; ++i) ss << "  ";
        ss << "[Child list incomplete.]\n";
      }
      while (SUCCEEDED(chr) && child && !truncated && !cancelled) {
        walk(child.p, depth + 1);
        ComPtr<IUIAutomationElement> next;
        chr = impl_->cache_req
                  ? impl_->walker->GetNextSiblingElementBuildCache(child.p, impl_->cache_req.p, next.put())
                  : impl_->walker->GetNextSiblingElement(child.p, next.put());
        if (FAILED(chr)) {
          has_unreadable = true;
          for (int i = 0; i <= depth; ++i) ss << "  ";
          ss << "[Child list incomplete.]\n";
          break;
        }
        child = std::move(next);
      }
    };

    walk(root.p, 0);
    if (cancelled) return Error::make(ErrorDomain::Cancelled, "CANCELLED", "UIA get_state cancelled");

    CuaUiaStateResult res;
    res.snapshot_id = snap.id;
    res.tree_text = ss.str();
    res.element_count = count;
    res.truncated = truncated;
    res.has_unreadable_elements = has_unreadable;
    res.window = win;

    const std::string recorded_id = snap.id;
    const uintptr_t recorded_hwnd = snap.hwnd_val;
    auto& deque_ref = impl_->session_snaps[sid];
    deque_ref.push_back(std::move(snap));
    while (deque_ref.size() > 4) deque_ref.pop_front();
    {
      std::scoped_lock hlk(impl_->snap_hwnd_mu);
      auto& hq = impl_->snap_hwnds[sid];
      hq.emplace_back(recorded_id, recorded_hwnd);
      while (hq.size() > 4) hq.pop_front();
    }
    return res;
  });
}

Result<nlohmann::json> CuaUiaEngine::listActions(std::string_view session_id,
                                                 std::string_view snapshot_id,
                                                 std::string_view element_id) {
  return impl_->runOnMta([&]() -> Result<nlohmann::json> {
    auto el = impl_->findElementOnMta(session_id, snapshot_id, element_id);
    if (!el) return el.error();
    nlohmann::json actions = nlohmann::json::array();
    auto add = [&](const char* name, const char* arg_desc) {
      actions.push_back({{"action", name}, {"argument", arg_desc}});
    };
    add("SetFocus", "none");
    if (hasPattern(el->p, UIA_InvokePatternId)) add("Invoke.Invoke", "none");
    if (hasPattern(el->p, UIA_TogglePatternId)) add("Toggle.Toggle", "none");
    if (hasPattern(el->p, UIA_ValuePatternId)) add("Value.SetValue", "string");
    if (hasPattern(el->p, UIA_ExpandCollapsePatternId)) {
      add("ExpandCollapse.Expand", "none");
      add("ExpandCollapse.Collapse", "none");
    }
    if (hasPattern(el->p, UIA_SelectionItemPatternId)) {
      add("SelectionItem.Select", "none");
      add("SelectionItem.AddToSelection", "none");
      add("SelectionItem.RemoveFromSelection", "none");
    }
    if (hasPattern(el->p, UIA_ScrollItemPatternId)) add("ScrollItem.ScrollIntoView", "none");
    if (hasPattern(el->p, UIA_RangeValuePatternId)) add("RangeValue.SetValue", "number");
    if (hasPattern(el->p, UIA_TextPatternId)) add("Text.SelectText", "use select_text action");
    return nlohmann::json{{"element_id", std::string(element_id)}, {"actions", std::move(actions)}};
  });
}

Result<nlohmann::json> CuaUiaEngine::performAction(std::string_view session_id,
                                                   std::string_view snapshot_id,
                                                   std::string_view element_id,
                                                   std::string_view action,
                                                   const nlohmann::json& argument) {
  const std::string act_low = toLowerAscii(trimAscii(action));
  return impl_->runOnMta([&]() -> Result<nlohmann::json> {
    auto el = impl_->findElementOnMta(session_id, snapshot_id, element_id);
    if (!el) return el.error();
    HRESULT hr = E_NOTIMPL;
    if (act_low == "setfocus" || act_low == "focus") {
      hr = (*el)->SetFocus();
    } else if (act_low == "invoke.invoke" || act_low == "invoke") {
      ComPtr<IUIAutomationInvokePattern> pat;
      if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(pat.put()))) && pat) hr = pat->Invoke();
    } else if (act_low == "toggle.toggle" || act_low == "toggle") {
      ComPtr<IUIAutomationTogglePattern> pat;
      if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_TogglePatternId, IID_PPV_ARGS(pat.put()))) && pat) hr = pat->Toggle();
    } else if (act_low == "value.setvalue" || act_low == "setvalue") {
      ComPtr<IUIAutomationValuePattern> pat;
      if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(pat.put()))) && pat) {
        ScopedBstr v(argument.is_string() ? argument.get<std::string>() : argument.dump());
        hr = pat->SetValue(v.v);
      }
    } else if (act_low == "expandcollapse.expand" || act_low == "expand") {
      ComPtr<IUIAutomationExpandCollapsePattern> pat;
      if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_ExpandCollapsePatternId, IID_PPV_ARGS(pat.put()))) && pat) hr = pat->Expand();
    } else if (act_low == "expandcollapse.collapse" || act_low == "collapse") {
      ComPtr<IUIAutomationExpandCollapsePattern> pat;
      if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_ExpandCollapsePatternId, IID_PPV_ARGS(pat.put()))) && pat) hr = pat->Collapse();
    } else if (act_low == "selectionitem.select" || act_low == "select") {
      ComPtr<IUIAutomationSelectionItemPattern> pat;
      if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_SelectionItemPatternId, IID_PPV_ARGS(pat.put()))) && pat) hr = pat->Select();
    } else if (act_low == "selectionitem.addtoselection") {
      ComPtr<IUIAutomationSelectionItemPattern> pat;
      if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_SelectionItemPatternId, IID_PPV_ARGS(pat.put()))) && pat) hr = pat->AddToSelection();
    } else if (act_low == "selectionitem.removefromselection") {
      ComPtr<IUIAutomationSelectionItemPattern> pat;
      if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_SelectionItemPatternId, IID_PPV_ARGS(pat.put()))) && pat) hr = pat->RemoveFromSelection();
    } else if (act_low == "scrollitem.scrollintoview" || act_low == "scrollintoview") {
      ComPtr<IUIAutomationScrollItemPattern> pat;
      if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_ScrollItemPatternId, IID_PPV_ARGS(pat.put()))) && pat) hr = pat->ScrollIntoView();
    } else if (act_low == "rangevalue.setvalue") {
      ComPtr<IUIAutomationRangeValuePattern> pat;
      if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_RangeValuePatternId, IID_PPV_ARGS(pat.put()))) && pat) {
        const double val = argument.is_number() ? argument.get<double>() : 0.0;
        hr = pat->SetValue(val);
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
  });
}

Result<nlohmann::json> CuaUiaEngine::invokeElement(std::string_view session_id,
                                                   std::string_view snapshot_id,
                                                   std::string_view element_id) {
  return impl_->runOnMta([&]() -> Result<nlohmann::json> {
    auto el = impl_->findElementOnMta(session_id, snapshot_id, element_id);
    if (!el) return el.error();
    ComPtr<IUIAutomationInvokePattern> inv;
    if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(inv.put()))) && inv) {
      if (SUCCEEDED(inv->Invoke())) {
        return nlohmann::json{{"dispatched", true}, {"pattern", "Invoke.Invoke"}, {"element_id", std::string(element_id)}};
      }
    }
    ComPtr<IUIAutomationTogglePattern> tog;
    if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_TogglePatternId, IID_PPV_ARGS(tog.put()))) && tog) {
      if (SUCCEEDED(tog->Toggle())) {
        return nlohmann::json{{"dispatched", true}, {"pattern", "Toggle.Toggle"}, {"element_id", std::string(element_id)}};
      }
    }
    ComPtr<IUIAutomationSelectionItemPattern> sel;
    if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_SelectionItemPatternId, IID_PPV_ARGS(sel.put()))) && sel) {
      if (SUCCEEDED(sel->Select())) {
        return nlohmann::json{{"dispatched", true}, {"pattern", "SelectionItem.Select"}, {"element_id", std::string(element_id)}};
      }
    }
    ComPtr<IUIAutomationExpandCollapsePattern> exp;
    if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_ExpandCollapsePatternId, IID_PPV_ARGS(exp.put()))) && exp) {
      ExpandCollapseState st = ExpandCollapseState_Collapsed;
      exp->get_CurrentExpandCollapseState(&st);
      const HRESULT hr = (st == ExpandCollapseState_Expanded) ? exp->Collapse() : exp->Expand();
      if (SUCCEEDED(hr)) {
        return nlohmann::json{{"dispatched", true}, {"pattern", "ExpandCollapse"}, {"element_id", std::string(element_id)}};
      }
    }
    return Error::make(ErrorDomain::Tool, "UNSUPPORTED_ACTION",
                       "Element does not support Invoke/Toggle/Select/ExpandCollapse; try click with element_id");
  });
}

Result<nlohmann::json> CuaUiaEngine::setElementValue(std::string_view session_id,
                                                     std::string_view snapshot_id,
                                                     std::string_view element_id,
                                                     std::string_view value) {
  return impl_->runOnMta([&]() -> Result<nlohmann::json> {
    auto el = impl_->findElementOnMta(session_id, snapshot_id, element_id);
    if (!el) return el.error();
    ComPtr<IUIAutomationValuePattern> pat;
    if (FAILED((*el)->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(pat.put()))) || !pat) {
      return Error::make(ErrorDomain::Tool, "UNSUPPORTED_ACTION",
                         "Element does not support ValuePattern; focus it and use type_text or paste");
    }
    BOOL ro = FALSE;
    if (SUCCEEDED(pat->get_CurrentIsReadOnly(&ro)) && ro) {
      return Error::make(ErrorDomain::Tool, "READ_ONLY", "Target element ValuePattern is read-only");
    }
    ScopedBstr bval(value);
    const HRESULT hr = pat->SetValue(bval.v);
    if (FAILED(hr)) {
      return Error::make(ErrorDomain::Tool, "UIA_ACTION_FAILED",
                         "Value.SetValue failed (HRESULT=" + std::to_string(static_cast<long>(hr)) + ")");
    }
    return nlohmann::json{{"dispatched", true}, {"element_id", std::string(element_id)}, {"length", value.size()}};
  });
}

Result<nlohmann::json> CuaUiaEngine::selectElementText(std::string_view session_id,
                                                       std::string_view snapshot_id,
                                                       std::string_view element_id,
                                                       std::string_view text,
                                                       std::string_view selection_type) {
  const std::string stype = toLowerAscii(selection_type.empty() ? "text" : selection_type);
  return impl_->runOnMta([&]() -> Result<nlohmann::json> {
    auto el = impl_->findElementOnMta(session_id, snapshot_id, element_id);
    if (!el) return el.error();
    ComPtr<IUIAutomationTextPattern> pat;
    if (FAILED((*el)->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(pat.put()))) || !pat) {
      return Error::make(ErrorDomain::Tool, "UNSUPPORTED_ACTION", "Element does not support TextPattern");
    }
    ComPtr<IUIAutomationTextRange> doc_range;
    if (FAILED(pat->get_DocumentRange(doc_range.put())) || !doc_range) {
      return Error::make(ErrorDomain::Tool, "UIA_ACTION_FAILED", "Failed to read TextPattern DocumentRange");
    }
    ScopedBstr query(text);
    ComPtr<IUIAutomationTextRange> found;
    if (FAILED(doc_range->FindText(query.v, FALSE, FALSE, found.put())) || !found) {
      return Error::make(ErrorDomain::Tool, "TEXT_NOT_FOUND", "Text not found in target element");
    }
    if (stype == "cursor_before") {
      found->MoveEndpointByRange(TextPatternRangeEndpoint_End, found.p, TextPatternRangeEndpoint_Start);
    } else if (stype == "cursor_after") {
      found->MoveEndpointByRange(TextPatternRangeEndpoint_Start, found.p, TextPatternRangeEndpoint_End);
    }
    (*el)->SetFocus();
    const HRESULT hr = found->Select();
    if (FAILED(hr)) {
      return Error::make(ErrorDomain::Tool, "UIA_ACTION_FAILED",
                         "TextRange.Select failed (HRESULT=" + std::to_string(static_cast<long>(hr)) + ")");
    }
    return nlohmann::json{{"dispatched", true}, {"element_id", std::string(element_id)}, {"selection_type", stype}};
  });
}

Result<CuaElementPoint> CuaUiaEngine::locateElementCenter(std::string_view session_id,
                                                          std::string_view snapshot_id,
                                                          std::string_view element_id) {
  return impl_->runOnMta([&]() -> Result<CuaElementPoint> {
    uintptr_t snap_hwnd = 0;
    auto el = impl_->findElementOnMta(session_id, snapshot_id, element_id, &snap_hwnd);
    if (!el) return el.error();
    ComPtr<IUIAutomationScrollItemPattern> scr;
    if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_ScrollItemPatternId, IID_PPV_ARGS(scr.put()))) && scr) {
      (void)scr->ScrollIntoView();
    }
    RECT rc{};
    if (FAILED((*el)->get_CurrentBoundingRectangle(&rc)) || rc.right <= rc.left || rc.bottom <= rc.top) {
      return Error::make(ErrorDomain::Tool, "ELEMENT_NOT_VISIBLE",
                         "Target UIA element has empty or offscreen bounding rectangle");
    }
    CuaElementPoint pt;
    pt.hwnd_val = snap_hwnd;
    pt.left = rc.left;
    pt.top = rc.top;
    pt.width = rc.right - rc.left;
    pt.height = rc.bottom - rc.top;
    pt.screen_x = rc.left + pt.width / 2;
    pt.screen_y = rc.top + pt.height / 2;
    ScopedBstr name_b;
    (*el)->get_CurrentName(&name_b.v);
    pt.name = cleanOneLine(name_b.toUtf8(), 80);
    CONTROLTYPEID ct = 0;
    (*el)->get_CurrentControlType(&ct);
    pt.control_type = controlTypeName(ct);
    return pt;
  });
}

uintptr_t CuaUiaEngine::snapshotWindowHwnd(std::string_view session_id,
                                           std::string_view snapshot_id) const {
  std::scoped_lock lk(impl_->snap_hwnd_mu);
  auto sit = impl_->snap_hwnds.find(std::string(session_id));
  if (sit == impl_->snap_hwnds.end() || sit->second.empty()) return 0;
  for (auto it = sit->second.rbegin(); it != sit->second.rend(); ++it) {
    if (snapshot_id.empty() || it->first == snapshot_id) return it->second;
  }
  return 0;
}

void CuaUiaEngine::clearSession(std::string_view session_id) {
  const std::string sid(session_id);
  {
    std::scoped_lock lk(impl_->snap_hwnd_mu);
    impl_->snap_hwnds.erase(sid);
  }
  impl_->runOnMta([this, sid]() { impl_->session_snaps.erase(sid); });
}

#else

struct CuaUiaEngine::Impl {};
CuaUiaEngine::CuaUiaEngine() : impl_(std::make_unique<Impl>()) {}
CuaUiaEngine::~CuaUiaEngine() = default;
Result<CuaUiaStateResult> CuaUiaEngine::getState(std::string_view, const CuaWindowInfo&, bool, int, int, int64_t, std::stop_token) {
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
}
Result<nlohmann::json> CuaUiaEngine::listActions(std::string_view, std::string_view, std::string_view) {
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
}
Result<nlohmann::json> CuaUiaEngine::performAction(std::string_view, std::string_view, std::string_view, std::string_view, const nlohmann::json&) {
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
}
Result<nlohmann::json> CuaUiaEngine::invokeElement(std::string_view, std::string_view, std::string_view) {
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
}
Result<nlohmann::json> CuaUiaEngine::setElementValue(std::string_view, std::string_view, std::string_view, std::string_view) {
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
}
Result<nlohmann::json> CuaUiaEngine::selectElementText(std::string_view, std::string_view, std::string_view, std::string_view, std::string_view) {
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
}
Result<CuaElementPoint> CuaUiaEngine::locateElementCenter(std::string_view, std::string_view, std::string_view) {
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
}
uintptr_t CuaUiaEngine::snapshotWindowHwnd(std::string_view, std::string_view) const { return 0; }
void CuaUiaEngine::clearSession(std::string_view) {}

#endif

}  // namespace dsh::plugin::cua
