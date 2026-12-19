#include "plugin/desktop/cua/cua_types.h"

#include "plugin/desktop/cua/cua_uia_diff.h"
#include "plugin/desktop/cua/cua_uia_internal.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>

namespace dsh::plugin::cua {

#ifdef _WIN32

using detail::ComPtr;
using detail::ScopedBstr;
using detail::cleanOneLine;
using detail::controlTypeName;
using detail::readCachedRuntimeId;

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
  CuaUiaDiffTracker diff_tracker;
  uint64_t next_snap_seq = 1;

  // 轻量级快照窗口句柄索引（每会话最多 4 条，供非 MTA 线程 O(1) 续期边框与 UIPI 校验）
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
      cache_req->AddProperty(UIA_IsPasswordPropertyId);
      cache_req->AddProperty(UIA_RuntimeIdPropertyId);
      cache_req->AddProperty(UIA_ValueValuePropertyId);
      cache_req->AddProperty(UIA_ToggleToggleStatePropertyId);
      cache_req->AddProperty(UIA_SelectionItemIsSelectedPropertyId);
      cache_req->AddProperty(UIA_ExpandCollapseExpandCollapseStatePropertyId);
      // 一次性缓存全部高价值 Pattern 可用性标志，消除 list_actions 的 N 次跨进程 COM 调用
      cache_req->AddProperty(UIA_IsInvokePatternAvailablePropertyId);
      cache_req->AddProperty(UIA_IsTogglePatternAvailablePropertyId);
      cache_req->AddProperty(UIA_IsValuePatternAvailablePropertyId);
      cache_req->AddProperty(UIA_IsExpandCollapsePatternAvailablePropertyId);
      cache_req->AddProperty(UIA_IsSelectionItemPatternAvailablePropertyId);
      cache_req->AddProperty(UIA_IsScrollItemPatternAvailablePropertyId);
      cache_req->AddProperty(UIA_IsRangeValuePatternAvailablePropertyId);
      cache_req->AddProperty(UIA_IsScrollPatternAvailablePropertyId);
      cache_req->AddProperty(UIA_IsWindowPatternAvailablePropertyId);
      cache_req->AddProperty(UIA_IsTransformPatternAvailablePropertyId);
      cache_req->AddProperty(UIA_IsTextPatternAvailablePropertyId);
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
      if (task) {
        try {
          task();
        } catch (...) {
        }
      }
    }
    diff_tracker.detachAll(uia.p);
    session_snaps.clear();
    cache_req.reset();
    walker.reset();
    uia.reset();
    if (owned) CoUninitialize();
  }

  template <typename Fn>
  auto runOnMta(Fn&& fn, int64_t wait_timeout_ms = 15'000) -> decltype(fn()) {
    using Ret = decltype(fn());
    auto prom = std::make_shared<std::promise<Ret>>();
    auto fut = prom->get_future();
    // 调用方超时返回后置位：队列中尚未开始的任务（尤其是写操作）必须跳过，不能稍后落地
    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    {
      std::scoped_lock lk(q_mu);
      if (stopping) {
        if constexpr (!std::is_void_v<Ret>) {
          return Error::make(ErrorDomain::Cancelled, "CANCELLED", "UIA engine shutting down");
        } else {
          return;
        }
      }
      queue.push_back([this, prom, cancelled, f = std::forward<Fn>(fn)]() mutable {
        if (cancelled->load(std::memory_order_acquire)) return;
        initComOnMta();
        if constexpr (std::is_void_v<Ret>) {
          try {
            f();
          } catch (...) {
          }
          prom->set_value();
        } else {
          try {
            prom->set_value(f());
          } catch (const std::exception& ex) {
            prom->set_value(Error::make(ErrorDomain::Tool, "UIA_EXCEPTION", ex.what()));
          } catch (...) {
            prom->set_value(Error::make(ErrorDomain::Tool, "UIA_EXCEPTION", "Unexpected UIA worker error"));
          }
        }
      });
    }
    q_cv.notify_one();
    const auto eff_wait = std::chrono::milliseconds(std::clamp<int64_t>(wait_timeout_ms, 1000, 65'000));
    if constexpr (!std::is_void_v<Ret>) {
      if (fut.wait_for(eff_wait) != std::future_status::ready) {
        cancelled->store(true, std::memory_order_release);
        return Error::make(ErrorDomain::Tool, "UIA_TIMEOUT",
                           "UI Automation call timed out waiting on target window");
      }
      return fut.get();
    } else {
      if (fut.wait_for(eff_wait) != std::future_status::ready) {
        cancelled->store(true, std::memory_order_release);
      }
    }
  }

  void postToMta(std::function<void()> fn) {
    std::scoped_lock lk(q_mu);
    if (stopping) return;
    queue.push_back([this, f = std::move(fn)]() mutable {
      try {
        initComOnMta();
        f();
      } catch (...) {
      }
    });
    q_cv.notify_one();
  }

  // 将 UIA 动作映射到其依赖的 Pattern 可用性属性（0 表示无需特定 Pattern 或未知动作）
  static PROPERTYID requiredPatternProperty(std::string_view action) {
    const std::string low = toLowerAscii(trimAscii(action));
    if (low == "invoke" || low == "invoke.invoke") return UIA_IsInvokePatternAvailablePropertyId;
    if (low == "toggle" || low == "toggle.toggle") return UIA_IsTogglePatternAvailablePropertyId;
    if (low == "setvalue" || low == "value.setvalue") return UIA_IsValuePatternAvailablePropertyId;
    if (low == "expand" || low == "expandcollapse.expand" || low == "collapse" ||
        low == "expandcollapse.collapse") {
      return UIA_IsExpandCollapsePatternAvailablePropertyId;
    }
    if (low == "select" || low.starts_with("selectionitem.")) return UIA_IsSelectionItemPatternAvailablePropertyId;
    if (low == "scrollintoview" || low == "scrollitem.scrollintoview") {
      return UIA_IsScrollItemPatternAvailablePropertyId;
    }
    if (low == "rangevalue.setvalue") return UIA_IsRangeValuePatternAvailablePropertyId;
    if (low == "scroll" || low == "scroll.scroll" || low == "setscrollpercent" ||
        low == "scroll.setscrollpercent") {
      return UIA_IsScrollPatternAvailablePropertyId;
    }
    if (low.starts_with("window.") || low == "close" || low == "setwindowvisualstate") {
      return UIA_IsWindowPatternAvailablePropertyId;
    }
    if (low.starts_with("transform.") || low == "move" || low == "resize" || low == "rotate") {
      return UIA_IsTransformPatternAvailablePropertyId;
    }
    return 0;
  }

  static bool patternAvailable(IUIAutomationElement* el, PROPERTYID prop_id) {
    VARIANT v;
    VariantInit(&v);
    bool avail = false;
    if (SUCCEEDED(el->GetCachedPropertyValue(prop_id, &v)) && v.vt == VT_BOOL) {
      avail = (v.boolVal == VARIANT_TRUE);
    } else {
      VariantClear(&v);
      VariantInit(&v);
      if (SUCCEEDED(el->GetCurrentPropertyValue(prop_id, &v)) && v.vt == VT_BOOL) {
        avail = (v.boolVal == VARIANT_TRUE);
      }
    }
    VariantClear(&v);
    return avail;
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
                                                 std::stop_token stop,
                                                 bool show_diff,
                                                 bool include_menus) {
  const std::string sid(session_id);
  const CuaWindowInfo win_copy = win;
  const int eff_max_el = std::clamp(max_elements, 1, 10000);
  const int eff_max_depth = std::clamp(max_depth, 1, 100);
  const int64_t eff_timeout = std::clamp<int64_t>(timeout_ms, 1000, 60'000);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(eff_timeout);

  // 所有入参按值捕获：即使调用方超时返回，MTA 后台任务仍在执行时也绝不悬空引用栈帧
  return impl_->runOnMta(
      [this, sid, win = win_copy, details, eff_max_el, eff_max_depth, deadline, stop, show_diff, include_menus]()
          -> Result<CuaUiaStateResult> {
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
    std::vector<CuaUiaNodeRecord> records;
    records.reserve(256);
    int count = 0;
    int visited = 0;
    bool truncated = false;
    bool has_unreadable = false;
    bool cancelled = false;

    std::function<void(IUIAutomationElement*, int, int)> walk = [&](IUIAutomationElement* el, int depth, int parent_idx) {
      if (!el || truncated || cancelled) return;
      if (depth >= eff_max_depth) { truncated = true; return; }
      if ((++visited & 31) == 0) {
        if (stop.stop_requested()) { cancelled = true; return; }
        if (std::chrono::steady_clock::now() >= deadline) { truncated = true; return; }
      }
      if (count >= eff_max_el) { truncated = true; return; }

      CONTROLTYPEID ct = 0;
      if (FAILED(el->get_CachedControlType(&ct))) {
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

      // 严格识别密码输入框：标记 [password] 且跳过全部文本/值读取，防止凭据泄漏到上下文
      BOOL is_password = FALSE;
      el->get_CachedIsPassword(&is_password);

      const std::string eid = "e" + std::to_string(++count);
      snap.elements.emplace(eid, ComPtr<IUIAutomationElement>(el));

      std::ostringstream fp;
      fp << controlTypeName(ct);
      if (!name.empty()) fp << " \"" << name << "\"";

      if (is_password) {
        fp << " [password]";
      } else {
        VARIANT val_var;
        VariantInit(&val_var);
        if (SUCCEEDED(el->GetCachedPropertyValue(UIA_ValueValuePropertyId, &val_var)) &&
            val_var.vt == VT_BSTR && val_var.bstrVal && *val_var.bstrVal) {
          const std::string v = cleanOneLine(utf::wideToUtf8(val_var.bstrVal), 80);
          if (!v.empty() && v != name) fp << " value=\"" << v << "\"";
        }
        VariantClear(&val_var);
      }

      VARIANT tog_var;
      VariantInit(&tog_var);
      if (SUCCEEDED(el->GetCachedPropertyValue(UIA_ToggleToggleStatePropertyId, &tog_var)) && tog_var.vt == VT_I4) {
        if (tog_var.lVal == ToggleState_On) fp << " checked";
        else if (tog_var.lVal == ToggleState_Off) fp << " unchecked";
        else if (tog_var.lVal == ToggleState_Indeterminate) fp << " indeterminate";
      }
      VariantClear(&tog_var);

      VARIANT sel_var;
      VariantInit(&sel_var);
      if (SUCCEEDED(el->GetCachedPropertyValue(UIA_SelectionItemIsSelectedPropertyId, &sel_var)) &&
          sel_var.vt == VT_BOOL && sel_var.boolVal == VARIANT_TRUE) {
        fp << " selected";
      }
      VariantClear(&sel_var);

      if (!enabled) fp << " disabled";

      const std::string fingerprint = fp.str();
      std::ostringstream line;
      line << "[" << eid << "] " << fingerprint;
      if (details) {
        ScopedBstr aid_b;
        el->get_CachedAutomationId(&aid_b.v);
        const std::string aid = cleanOneLine(aid_b.toUtf8(), 60);
        if (!aid.empty()) line << " id=\"" << aid << "\"";
        RECT rc{};
        if (SUCCEEDED(el->get_CachedBoundingRectangle(&rc)) && rc.right > rc.left && rc.bottom > rc.top) {
          line << " rect=[" << (rc.left - win.left) << "," << (rc.top - win.top) << ","
               << (rc.right - rc.left) << "x" << (rc.bottom - rc.top) << "]";
        }
      }
      const std::string line_str = line.str();
      for (int i = 0; i < depth; ++i) ss << "  ";
      ss << line_str << "\n";

      const int my_idx = static_cast<int>(records.size());
      records.push_back({parent_idx, depth, eid, readCachedRuntimeId(el), line_str, fingerprint});
      if (!include_menus && ct == UIA_MenuControlTypeId) {
        for (int i = 0; i <= depth; ++i) ss << "  ";
        ss << "[menu contents omitted; includeMenus:true]\n";
        return;
      }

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
        walk(child.p, depth + 1, my_idx);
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

    walk(root.p, 0, -1);
    if (cancelled) return Error::make(ErrorDomain::Cancelled, "CANCELLED", "UIA get_state cancelled");

    const std::string full_tree = ss.str();
    CuaUiaDiffOutput diff_out =
        impl_->diff_tracker.updateAndMaybeDiff(impl_->uia.p, root.p, sid, win.hwnd_val, records, full_tree, show_diff);

    CuaUiaStateResult res;
    res.snapshot_id = snap.id;
    res.tree_text = std::move(diff_out.text);
    res.element_count = count;
    res.truncated = truncated;
    res.has_unreadable_elements = has_unreadable;
    res.diff_applied = diff_out.diff_applied;
    res.diff_fallback_reason = std::move(diff_out.fallback_reason);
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
  }, eff_timeout + 2000);
}

Result<nlohmann::json> CuaUiaEngine::listActions(std::string_view session_id,
                                                 std::string_view snapshot_id,
                                                 std::string_view element_id,
                                                 const std::vector<std::string>& blocked_apps) {
  std::string sid(session_id), snap(snapshot_id), eid(element_id);
  std::vector<std::string> blocked = blocked_apps;
  return impl_->runOnMta([this, sid = std::move(sid), snap = std::move(snap), eid = std::move(eid),
                          blocked = std::move(blocked)]() -> Result<nlohmann::json> {
    uintptr_t matched_hwnd = 0;
    auto el = impl_->findElementOnMta(sid, snap, eid, &matched_hwnd);
    if (!el) return el.error();
    if (matched_hwnd != 0) {
      if (auto blk = checkNotBlockedWindowHwnd(matched_hwnd, blocked); !blk) return blk.error();
    }
    return detail::listUiaElementActions(el->p, eid);
  });
}

Result<nlohmann::json> CuaUiaEngine::performAction(std::string_view session_id,
                                                   std::string_view snapshot_id,
                                                   std::string_view element_id,
                                                   std::string_view action,
                                                   const nlohmann::json& argument,
                                                   const std::vector<std::string>& blocked_apps) {
  std::string sid(session_id), snap(snapshot_id), eid(element_id), act(action);
  nlohmann::json arg_copy = argument;
  std::vector<std::string> blocked = blocked_apps;
  return impl_->runOnMta(
      [this, sid = std::move(sid), snap = std::move(snap), eid = std::move(eid), act = std::move(act),
       arg = std::move(arg_copy), blocked = std::move(blocked)]() -> Result<nlohmann::json> {
        uintptr_t matched_hwnd = 0;
        auto el = impl_->findElementOnMta(sid, snap, eid, &matched_hwnd);
        if (!el) return el.error();
        if (matched_hwnd != 0) {
          if (auto blk = checkNotBlockedWindowHwnd(matched_hwnd, blocked); !blk) return blk.error();
          if (auto uipi = requireWindowControllable(matched_hwnd); !uipi) return uipi.error();
        }
        auto r = detail::performUiaElementAction(el->p, eid, act, arg);
        // 目标缺少所需 Pattern 时按契约归类为 UNSUPPORTED_ACTION，而不是笼统的 UIA_ACTION_FAILED
        if (!r && r.error().code == "UIA_ACTION_FAILED") {
          const PROPERTYID need = Impl::requiredPatternProperty(act);
          if (need != 0 && !Impl::patternAvailable(el->p, need)) {
            return Error::make(ErrorDomain::Tool, "UNSUPPORTED_ACTION",
                               "Element does not support the requested UIA pattern; call list_actions to inspect available actions");
          }
        }
        return r;
      });
}

Result<nlohmann::json> CuaUiaEngine::invokeElement(std::string_view session_id,
                                                   std::string_view snapshot_id,
                                                   std::string_view element_id,
                                                   const std::vector<std::string>& blocked_apps) {
  std::string sid(session_id), snap(snapshot_id), eid(element_id);
  std::vector<std::string> blocked = blocked_apps;
  return impl_->runOnMta([this, sid = std::move(sid), snap = std::move(snap), eid = std::move(eid),
                          blocked = std::move(blocked)]() -> Result<nlohmann::json> {
    uintptr_t matched_hwnd = 0;
    auto el = impl_->findElementOnMta(sid, snap, eid, &matched_hwnd);
    if (!el) return el.error();
    if (matched_hwnd != 0) {
      if (auto blk = checkNotBlockedWindowHwnd(matched_hwnd, blocked); !blk) return blk.error();
      if (auto uipi = requireWindowControllable(matched_hwnd); !uipi) return uipi.error();
    }
    ComPtr<IUIAutomationInvokePattern> inv;
    if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(inv.put()))) && inv) {
      if (SUCCEEDED(inv->Invoke())) {
        return nlohmann::json{{"dispatched", true}, {"pattern", "Invoke.Invoke"}, {"element_id", eid}};
      }
    }
    ComPtr<IUIAutomationTogglePattern> tog;
    if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_TogglePatternId, IID_PPV_ARGS(tog.put()))) && tog) {
      if (SUCCEEDED(tog->Toggle())) {
        return nlohmann::json{{"dispatched", true}, {"pattern", "Toggle.Toggle"}, {"element_id", eid}};
      }
    }
    ComPtr<IUIAutomationSelectionItemPattern> sel;
    if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_SelectionItemPatternId, IID_PPV_ARGS(sel.put()))) && sel) {
      if (SUCCEEDED(sel->Select())) {
        return nlohmann::json{{"dispatched", true}, {"pattern", "SelectionItem.Select"}, {"element_id", eid}};
      }
    }
    ComPtr<IUIAutomationExpandCollapsePattern> exp;
    if (SUCCEEDED((*el)->GetCurrentPatternAs(UIA_ExpandCollapsePatternId, IID_PPV_ARGS(exp.put()))) && exp) {
      ExpandCollapseState st = ExpandCollapseState_Collapsed;
      exp->get_CurrentExpandCollapseState(&st);
      const HRESULT hr = (st == ExpandCollapseState_Expanded) ? exp->Collapse() : exp->Expand();
      if (SUCCEEDED(hr)) {
        return nlohmann::json{{"dispatched", true}, {"pattern", "ExpandCollapse"}, {"element_id", eid}};
      }
    }
    return Error::make(ErrorDomain::Tool, "UNSUPPORTED_ACTION",
                       "Element does not support Invoke/Toggle/Select/ExpandCollapse; try click with element_id");
  });
}

Result<nlohmann::json> CuaUiaEngine::setElementValue(std::string_view session_id,
                                                     std::string_view snapshot_id,
                                                     std::string_view element_id,
                                                     std::string_view value,
                                                     const std::vector<std::string>& blocked_apps) {
  std::string sid(session_id), snap(snapshot_id), eid(element_id), val(value);
  std::vector<std::string> blocked = blocked_apps;
  return impl_->runOnMta(
      [this, sid = std::move(sid), snap = std::move(snap), eid = std::move(eid), val = std::move(val),
       blocked = std::move(blocked)]() -> Result<nlohmann::json> {
        uintptr_t matched_hwnd = 0;
        auto el = impl_->findElementOnMta(sid, snap, eid, &matched_hwnd);
        if (!el) return el.error();
        if (matched_hwnd != 0) {
          if (auto blk = checkNotBlockedWindowHwnd(matched_hwnd, blocked); !blk) return blk.error();
          if (auto uipi = requireWindowControllable(matched_hwnd); !uipi) return uipi.error();
        }
        ComPtr<IUIAutomationValuePattern> pat;
        if (FAILED((*el)->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(pat.put()))) || !pat) {
          return Error::make(ErrorDomain::Tool, "UNSUPPORTED_ACTION",
                             "Element does not support ValuePattern; focus it and use type_text or paste");
        }
        BOOL ro = FALSE;
        if (SUCCEEDED(pat->get_CurrentIsReadOnly(&ro)) && ro) {
          return Error::make(ErrorDomain::Tool, "READ_ONLY", "Target element ValuePattern is read-only");
        }
        ScopedBstr bval(val);
        const HRESULT hr = pat->SetValue(bval.v);
        if (FAILED(hr)) {
          return Error::make(ErrorDomain::Tool, "UIA_ACTION_FAILED",
                             "Value.SetValue failed (HRESULT=" + std::to_string(static_cast<long>(hr)) + ")");
        }
        return nlohmann::json{{"dispatched", true}, {"element_id", eid}, {"length", val.size()}};
      });
}

Result<nlohmann::json> CuaUiaEngine::selectElementText(std::string_view session_id,
                                                       std::string_view snapshot_id,
                                                       std::string_view element_id,
                                                       std::string_view text,
                                                       std::string_view selection_type,
                                                       std::string_view prefix,
                                                       std::string_view suffix,
                                                       const std::vector<std::string>& blocked_apps) {
  std::string sid(session_id), snap(snapshot_id), eid(element_id), txt(text),
      sel_type(selection_type), pre(prefix), suf(suffix);
  std::vector<std::string> blocked = blocked_apps;
  return impl_->runOnMta(
      [this, sid = std::move(sid), snap = std::move(snap), eid = std::move(eid), txt = std::move(txt),
       sel_type = std::move(sel_type), pre = std::move(pre), suf = std::move(suf),
       blocked = std::move(blocked)]() -> Result<nlohmann::json> {
        uintptr_t matched_hwnd = 0;
        auto el = impl_->findElementOnMta(sid, snap, eid, &matched_hwnd);
        if (!el) return el.error();
        if (matched_hwnd != 0) {
          if (auto blk = checkNotBlockedWindowHwnd(matched_hwnd, blocked); !blk) return blk.error();
          if (auto uipi = requireWindowControllable(matched_hwnd); !uipi) return uipi.error();
        }
        return detail::selectUiaElementText(el->p, eid, txt, sel_type, pre, suf);
      });
}

Result<CuaElementPoint> CuaUiaEngine::locateElementCenter(std::string_view session_id,
                                                          std::string_view snapshot_id,
                                                          std::string_view element_id,
                                                          uintptr_t expected_hwnd,
                                                          const std::vector<std::string>& blocked_apps) {
  std::string sid(session_id), snap(snapshot_id), eid(element_id);
  std::vector<std::string> blocked = blocked_apps;
  return impl_->runOnMta([this, sid = std::move(sid), snap = std::move(snap), eid = std::move(eid),
                          expected_hwnd, blocked = std::move(blocked)]() -> Result<CuaElementPoint> {
    uintptr_t snap_hwnd = 0;
    auto el = impl_->findElementOnMta(sid, snap, eid, &snap_hwnd);
    if (!el) return el.error();
    if (expected_hwnd != 0 && snap_hwnd != 0 && snap_hwnd != expected_hwnd) {
      return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT",
                         "Target element_id belongs to a different window than window_id");
    }
    // 执行 ScrollIntoView 前先复核黑名单与 UIPI 可控性，杜绝绕过阻断列表或跨权限触发滚动
    if (snap_hwnd != 0) {
      if (auto blk = checkNotBlockedWindowHwnd(snap_hwnd, blocked); !blk) return blk.error();
      if (auto uipi = requireWindowControllable(snap_hwnd); !uipi) return uipi.error();
    }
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
  // 空 snapshot_id 的回退查找可命中旧快照中的 element，与"最新快照窗口"并不一致；
  // 此时不提供窗口预检，交由 MTA 侧按实际匹配元素校验黑名单/UIPI。
  if (snapshot_id.empty()) return 0;
  std::scoped_lock lk(impl_->snap_hwnd_mu);
  auto sit = impl_->snap_hwnds.find(std::string(session_id));
  if (sit == impl_->snap_hwnds.end() || sit->second.empty()) return 0;
  for (auto it = sit->second.rbegin(); it != sit->second.rend(); ++it) {
    if (it->first == snapshot_id) return it->second;
  }
  return 0;
}

void CuaUiaEngine::notifyWindowClosed(uintptr_t hwnd_val) {
  if (hwnd_val == 0) return;
  // 异步投递至 MTA 线程摘除事件监听，严禁在 WinEventHook 回调线程阻塞等待
  impl_->postToMta([this, hwnd_val]() { impl_->diff_tracker.onWindowClosed(impl_->uia.p, hwnd_val); });
}

void CuaUiaEngine::clearSession(std::string_view session_id) {
  const std::string sid(session_id);
  {
    std::scoped_lock lk(impl_->snap_hwnd_mu);
    if (sid.empty()) impl_->snap_hwnds.clear();
    else impl_->snap_hwnds.erase(sid);
  }
  // 投递至单线程 FIFO MTA 队列异步清理：同步清除在途 getState 补写的 snap_hwnds，全局清理直接调用 detachAll
  impl_->postToMta([this, sid]() {
    {
      std::scoped_lock lk(impl_->snap_hwnd_mu);
      if (sid.empty()) impl_->snap_hwnds.clear();
      else impl_->snap_hwnds.erase(sid);
    }
    if (sid.empty()) {
      impl_->diff_tracker.detachAll(impl_->uia.p);
      impl_->session_snaps.clear();
    } else {
      impl_->diff_tracker.clearSession(impl_->uia.p, sid);
      impl_->session_snaps.erase(sid);
    }
  });
}

#else

struct CuaUiaEngine::Impl {};
CuaUiaEngine::CuaUiaEngine() : impl_(std::make_unique<Impl>()) {}
CuaUiaEngine::~CuaUiaEngine() = default;
Result<CuaUiaStateResult> CuaUiaEngine::getState(std::string_view, const CuaWindowInfo&, bool, int, int, int64_t, std::stop_token, bool, bool) {
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
}
Result<nlohmann::json> CuaUiaEngine::listActions(std::string_view, std::string_view, std::string_view, const std::vector<std::string>&) {
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
}
Result<nlohmann::json> CuaUiaEngine::performAction(std::string_view, std::string_view, std::string_view, std::string_view, const nlohmann::json&, const std::vector<std::string>&) {
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
}
Result<nlohmann::json> CuaUiaEngine::invokeElement(std::string_view, std::string_view, std::string_view, const std::vector<std::string>&) {
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
}
Result<nlohmann::json> CuaUiaEngine::setElementValue(std::string_view, std::string_view, std::string_view, std::string_view, const std::vector<std::string>&) {
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
}
Result<nlohmann::json> CuaUiaEngine::selectElementText(std::string_view, std::string_view, std::string_view, std::string_view, std::string_view, std::string_view, std::string_view, const std::vector<std::string>&) {
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
}
Result<CuaElementPoint> CuaUiaEngine::locateElementCenter(std::string_view, std::string_view, std::string_view, uintptr_t, const std::vector<std::string>&) {
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
}
uintptr_t CuaUiaEngine::snapshotWindowHwnd(std::string_view, std::string_view) const { return 0; }
void CuaUiaEngine::notifyWindowClosed(uintptr_t) {}
void CuaUiaEngine::clearSession(std::string_view) {}

#endif

}  // namespace dsh::plugin::cua
