#include "plugin/desktop/cua/cua_uia_diff.h"

#include "plugin/desktop/cua/cua_uia_internal.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <sstream>
#include <unordered_set>

namespace dsh::plugin::cua {

#ifdef _WIN32

namespace {

constexpr size_t kMaxWindowEvents = 50u;

int64_t steadyNowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// 每个窗口独立的 50 条 POD 事件有界日志（绝不持有 IUIAutomationElement*，按单调序号支持多会话独立消费）
struct WindowEventBucket {
  std::mutex mu;
  uint64_t next_seq = 1;
  uint64_t oldest_seq = 1;
  std::vector<std::pair<uint64_t, std::string>> events;

  void push(std::string rid) {
    std::scoped_lock lk(mu);
    const uint64_t seq = next_seq++;
    if (events.size() >= kMaxWindowEvents) {
      events.erase(events.begin());
      oldest_seq = events.empty() ? next_seq : events.front().first;
    }
    events.emplace_back(seq, std::move(rid));
  }

  void readSince(uint64_t last_seen_seq,
                 std::unordered_set<std::string>& out_rids,
                 bool& out_overflow,
                 uint64_t& out_cur_seq) {
    std::scoped_lock lk(mu);
    out_cur_seq = next_seq - 1u;
    if (out_cur_seq <= last_seen_seq) {
      out_overflow = false;
      return;
    }
    if (out_cur_seq - last_seen_seq > kMaxWindowEvents ||
        (!events.empty() && last_seen_seq + 1u < oldest_seq)) {
      out_overflow = true;
      return;
    }
    out_overflow = false;
    for (const auto& [seq, rid] : events) {
      if (seq > last_seen_seq && !rid.empty()) out_rids.insert(rid);
    }
  }
};

// 极轻量 COM 结构变更回调：仅将 SAFEARRAY RuntimeId 转为 POD 推入对应窗口桶
class StructureChangedHandler final : public IUIAutomationStructureChangedEventHandler {
public:
  explicit StructureChangedHandler(std::shared_ptr<WindowEventBucket> bucket) : bucket_(std::move(bucket)) {}

  ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(ref_.fetch_add(1, std::memory_order_relaxed) + 1); }
  ULONG STDMETHODCALLTYPE Release() override {
    const LONG n = ref_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (n == 0) delete this;
    return static_cast<ULONG>(n);
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IUIAutomationStructureChangedEventHandler)) {
      *ppv = static_cast<IUIAutomationStructureChangedEventHandler*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE HandleStructureChangedEvent(IUIAutomationElement* /*sender*/,
                                                        StructureChangeType /*changeType*/,
                                                        SAFEARRAY* runtimeId) override {
    // 绝不持锁调用 COM，先提取纯 POD 字符串再短锁入桶
    std::string rid = detail::formatRuntimeIdSafeArray(runtimeId);
    if (bucket_) bucket_->push(std::move(rid));
    return S_OK;
  }

private:
  std::atomic<LONG> ref_{1};
  std::shared_ptr<WindowEventBucket> bucket_;
};

// 极轻量 COM 属性变更回调：仅提取 sender RuntimeId 推入对应窗口桶，不保留 COM 指针
class PropertyChangedHandler final : public IUIAutomationPropertyChangedEventHandler {
public:
  explicit PropertyChangedHandler(std::shared_ptr<WindowEventBucket> bucket) : bucket_(std::move(bucket)) {}

  ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(ref_.fetch_add(1, std::memory_order_relaxed) + 1); }
  ULONG STDMETHODCALLTYPE Release() override {
    const LONG n = ref_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (n == 0) delete this;
    return static_cast<ULONG>(n);
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IUIAutomationPropertyChangedEventHandler)) {
      *ppv = static_cast<IUIAutomationPropertyChangedEventHandler*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE HandlePropertyChangedEvent(IUIAutomationElement* sender,
                                                       PROPERTYID /*propertyId*/,
                                                       VARIANT /*newValue*/) override {
    std::string rid;
    if (sender) {
      SAFEARRAY* sa = nullptr;
      if (SUCCEEDED(sender->GetRuntimeId(&sa)) && sa) {
        rid = detail::formatRuntimeIdSafeArray(sa);
        SafeArrayDestroy(sa);
      }
    }
    if (bucket_) bucket_->push(std::move(rid));
    return S_OK;
  }

private:
  std::atomic<LONG> ref_{1};
  std::shared_ptr<WindowEventBucket> bucket_;
};

struct BaselineNode {
  std::string runtime_id;
  std::string fingerprint;
  std::string label;
  int depth = 0;
};

struct BaselineTree {
  std::unordered_map<std::string, std::string> fp_by_rid;
  std::vector<BaselineNode> nodes;
  uint64_t event_seq = 0;
  bool has_missing_rid = false;
};

struct WindowListener {
  detail::ComPtr<IUIAutomationElement> root;
  std::shared_ptr<WindowEventBucket> bucket;
  StructureChangedHandler* struct_handler = nullptr;
  PropertyChangedHandler* prop_handler = nullptr;
  bool attempted_attach = false;
  int64_t last_used_ms = 0;
  std::unordered_set<std::string> sessions;
};

std::string baselineKey(std::string_view session_id, uintptr_t hwnd_val) {
  return std::string(session_id) + "#" + std::to_string(hwnd_val);
}

BaselineTree buildBaseline(const std::vector<CuaUiaNodeRecord>& nodes, uint64_t event_seq) {
  BaselineTree b;
  b.event_seq = event_seq;
  b.fp_by_rid.reserve(nodes.size());
  b.nodes.reserve(nodes.size());
  for (const auto& n : nodes) {
    if (n.runtime_id.empty()) {
      b.has_missing_rid = true;
      continue;
    }
    b.fp_by_rid[n.runtime_id] = n.fingerprint;
    b.nodes.push_back({n.runtime_id, n.fingerprint, n.line_text, n.depth});
  }
  return b;
}

}  // namespace

struct CuaUiaDiffTracker::Impl {
  std::unordered_map<uintptr_t, WindowListener> listeners;
  std::unordered_map<std::string, BaselineTree> baselines;

  void detachListener(IUIAutomation* uia, WindowListener& wl) {
    if (uia && wl.root) {
      if (wl.struct_handler) (void)uia->RemoveStructureChangedEventHandler(wl.root.p, wl.struct_handler);
      if (wl.prop_handler) (void)uia->RemovePropertyChangedEventHandler(wl.root.p, wl.prop_handler);
    }
    if (wl.struct_handler) {
      wl.struct_handler->Release();
      wl.struct_handler = nullptr;
    }
    if (wl.prop_handler) {
      wl.prop_handler->Release();
      wl.prop_handler = nullptr;
    }
    wl.attempted_attach = false;
    wl.root.reset();
  }

  WindowListener& ensureListener(IUIAutomation* uia,
                                 IUIAutomationElement* root,
                                 std::string_view session_id,
                                 uintptr_t hwnd_val) {
    auto& wl = listeners[hwnd_val];
    wl.last_used_ms = steadyNowMs();
    wl.sessions.emplace(session_id);
    if (!wl.bucket) wl.bucket = std::make_shared<WindowEventBucket>();
    if (!wl.attempted_attach && uia && root) {
      wl.attempted_attach = true;
      wl.root = detail::ComPtr<IUIAutomationElement>(root);
      wl.struct_handler = new StructureChangedHandler(wl.bucket);
      if (FAILED(uia->AddStructureChangedEventHandler(root, TreeScope_Subtree, nullptr, wl.struct_handler))) {
        wl.struct_handler->Release();
        wl.struct_handler = nullptr;
      }
      wl.prop_handler = new PropertyChangedHandler(wl.bucket);
      PROPERTYID props[] = {
          UIA_NamePropertyId,
          UIA_ValueValuePropertyId,
          UIA_ToggleToggleStatePropertyId,
          UIA_SelectionItemIsSelectedPropertyId,
          UIA_ExpandCollapseExpandCollapseStatePropertyId,
          UIA_IsEnabledPropertyId,
      };
      if (FAILED(uia->AddPropertyChangedEventHandlerNativeArray(
              root, TreeScope_Subtree, nullptr, wl.prop_handler, props, static_cast<int>(std::size(props))))) {
        wl.prop_handler->Release();
        wl.prop_handler = nullptr;
      }
    }
    return wl;
  }
};

CuaUiaDiffTracker::CuaUiaDiffTracker() : impl_(std::make_unique<Impl>()) {}
CuaUiaDiffTracker::~CuaUiaDiffTracker() = default;

CuaUiaDiffOutput CuaUiaDiffTracker::updateAndMaybeDiff(IUIAutomation* uia,
                                                       IUIAutomationElement* root,
                                                       std::string_view session_id,
                                                       uintptr_t hwnd_val,
                                                       const std::vector<CuaUiaNodeRecord>& nodes,
                                                       std::string_view full_tree_text,
                                                       bool want_diff) {
  pruneIdle(uia, 60'000);
  auto& wl = impl_->ensureListener(uia, root, session_id, hwnd_val);

  const std::string bkey = baselineKey(session_id, hwnd_val);
  auto bit = impl_->baselines.find(bkey);

  std::unordered_set<std::string> dirty_rids;
  bool overflow = false;
  uint64_t cur_event_seq = 0;
  const uint64_t prev_event_seq = (bit != impl_->baselines.end()) ? bit->second.event_seq : 0;
  wl.bucket->readSince(prev_event_seq, dirty_rids, overflow, cur_event_seq);

  CuaUiaDiffOutput out;
  if (!want_diff || bit == impl_->baselines.end()) {
    // 常规全量读取或首次尚无基线：保存最新基线并返回完整树（diff_applied = false）
    impl_->baselines[bkey] = buildBaseline(nodes, cur_event_seq);
    out.diff_applied = false;
    out.text = std::string(full_tree_text);
    return out;
  }

  // 先将旧基线移至栈局部，确保后续写入新基线后 removed 指针与数据均严格存活
  BaselineTree prev = std::move(bit->second);
  BaselineTree next = buildBaseline(nodes, cur_event_seq);
  const bool missing_rid = prev.has_missing_rid || next.has_missing_rid;
  impl_->baselines[bkey] = std::move(next);

  if (overflow || missing_rid) {
    out.diff_applied = false;
    out.fallback_reason = missing_rid ? "Incomplete RuntimeId metadata. Showing the current tree instead."
                                      : "Diff too large. Showing the current tree instead.";
    out.text = out.fallback_reason + "\n\n" + std::string(full_tree_text);
    return out;
  }

  std::unordered_set<std::string> cur_rids;
  cur_rids.reserve(nodes.size());
  for (const auto& n : nodes) {
    if (!n.runtime_id.empty()) cur_rids.insert(n.runtime_id);
  }

  // 标记新增、属性变化或命中事件桶的节点（0=无关, 1=祖先上下文, 2=新增, 3=变更）
  std::vector<uint8_t> mark(nodes.size(), 0);
  size_t change_count = 0;
  for (size_t i = 0; i < nodes.size(); ++i) {
    const auto& n = nodes[i];
    if (n.runtime_id.empty()) continue;
    auto pit = prev.fp_by_rid.find(n.runtime_id);
    if (pit == prev.fp_by_rid.end()) {
      mark[i] = 2;
      ++change_count;
    } else if (pit->second != n.fingerprint || dirty_rids.contains(n.runtime_id)) {
      mark[i] = 3;
      ++change_count;
    }
  }

  std::vector<const BaselineNode*> removed;
  for (const auto& old_n : prev.nodes) {
    if (!cur_rids.contains(old_n.runtime_id)) {
      removed.push_back(&old_n);
    }
  }

  if (change_count == 0 && removed.empty()) {
    out.diff_applied = true;
    out.text = "(No UI changes since previous snapshot.)\n";
    return out;
  }

  // 向上回溯标记最小祖先路径，保留上下文层次关系
  for (size_t i = 0; i < nodes.size(); ++i) {
    if (mark[i] >= 2) {
      int p = nodes[i].parent_idx;
      while (p >= 0 && static_cast<size_t>(p) < nodes.size()) {
        if (mark[static_cast<size_t>(p)] == 0) mark[static_cast<size_t>(p)] = 1;
        p = nodes[static_cast<size_t>(p)].parent_idx;
      }
    }
  }

  std::ostringstream ss;
  for (size_t i = 0; i < nodes.size(); ++i) {
    if (mark[i] == 0) continue;
    for (int d = 0; d < nodes[i].depth; ++d) ss << "  ";
    if (mark[i] == 2) ss << "[+] ";
    else if (mark[i] == 3) ss << "[~] ";
    ss << nodes[i].line_text << "\n";
  }
  if (!removed.empty()) {
    const size_t cap = std::min<size_t>(removed.size(), 25u);
    for (size_t i = 0; i < cap; ++i) {
      for (int d = 0; d < removed[i]->depth; ++d) ss << "  ";
      ss << "[-] " << removed[i]->label << "\n";
    }
    if (removed.size() > cap) {
      ss << "[-] ... (" << (removed.size() - cap) << " more removed element(s))\n";
    }
  }

  std::string diff_text = ss.str();
  if (diff_text.size() >= full_tree_text.size()) {
    out.diff_applied = false;
    out.fallback_reason = "Diff too large. Showing the current tree instead.";
    out.text = out.fallback_reason + "\n\n" + std::string(full_tree_text);
    return out;
  }

  out.diff_applied = true;
  out.text = std::move(diff_text);
  return out;
}

void CuaUiaDiffTracker::onWindowClosed(IUIAutomation* uia, uintptr_t hwnd_val) {
  auto it = impl_->listeners.find(hwnd_val);
  if (it != impl_->listeners.end()) {
    impl_->detachListener(uia, it->second);
    impl_->listeners.erase(it);
  }
  const std::string suffix = "#" + std::to_string(hwnd_val);
  std::erase_if(impl_->baselines, [&](const auto& kv) { return kv.first.ends_with(suffix); });
}

void CuaUiaDiffTracker::clearSession(IUIAutomation* uia, std::string_view session_id) {
  const std::string sid(session_id);
  const std::string prefix = sid + "#";
  std::erase_if(impl_->baselines, [&](const auto& kv) { return kv.first.starts_with(prefix); });
  for (auto it = impl_->listeners.begin(); it != impl_->listeners.end();) {
    it->second.sessions.erase(sid);
    if (it->second.sessions.empty()) {
      impl_->detachListener(uia, it->second);
      it = impl_->listeners.erase(it);
    } else {
      ++it;
    }
  }
}

void CuaUiaDiffTracker::pruneIdle(IUIAutomation* uia, int64_t idle_ms) {
  const int64_t now = steadyNowMs();
  for (auto it = impl_->listeners.begin(); it != impl_->listeners.end();) {
    if ((now - it->second.last_used_ms) > idle_ms || !IsWindow(reinterpret_cast<HWND>(it->first))) {
      impl_->detachListener(uia, it->second);
      const std::string suffix = "#" + std::to_string(it->first);
      std::erase_if(impl_->baselines, [&](const auto& kv) { return kv.first.ends_with(suffix); });
      it = impl_->listeners.erase(it);
    } else {
      ++it;
    }
  }
}

void CuaUiaDiffTracker::detachAll(IUIAutomation* uia) {
  for (auto& [_, wl] : impl_->listeners) {
    impl_->detachListener(uia, wl);
  }
  impl_->listeners.clear();
  impl_->baselines.clear();
}

#else

struct CuaUiaDiffTracker::Impl {};
CuaUiaDiffTracker::CuaUiaDiffTracker() : impl_(std::make_unique<Impl>()) {}
CuaUiaDiffTracker::~CuaUiaDiffTracker() = default;

#endif

}  // namespace dsh::plugin::cua
