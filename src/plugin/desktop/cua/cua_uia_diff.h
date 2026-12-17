#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
struct IUIAutomation;
struct IUIAutomationElement;
#endif

namespace dsh::plugin::cua {

// 单个 UIA 快照节点的规范化记录（供 RuntimeId 锚定增量 Diff 使用）
struct CuaUiaNodeRecord {
  int parent_idx = -1;
  int depth = 0;
  std::string element_id;   // 最新快照可调用 ID（e1, e2, ...）
  std::string runtime_id;   // 稳定 RuntimeId 键（如 "42/1234/5"）
  std::string line_text;    // 不含缩进与换行的渲染行文本
  std::string fingerprint;  // 与 eK 编号无关的节点语义指纹
};

struct CuaUiaDiffOutput {
  bool diff_applied = false;
  std::string text;
  std::string fallback_reason;
};

// 基于 RuntimeId 与按窗口分桶 COM 事件环形队列的 UIA 增量 Diff 追踪器（仅在 MTA 线程调用公开方法）
class CuaUiaDiffTracker {
public:
  CuaUiaDiffTracker();
  ~CuaUiaDiffTracker();

  CuaUiaDiffTracker(const CuaUiaDiffTracker&) = delete;
  CuaUiaDiffTracker& operator=(const CuaUiaDiffTracker&) = delete;

#ifdef _WIN32
  // 记录最新快照并按需投影紧凑 Diff；首次无基线或事件溢出/Diff 过大时自动回退完整树
  CuaUiaDiffOutput updateAndMaybeDiff(IUIAutomation* uia,
                                      IUIAutomationElement* root,
                                      std::string_view session_id,
                                      uintptr_t hwnd_val,
                                      const std::vector<CuaUiaNodeRecord>& nodes,
                                      std::string_view full_tree_text,
                                      bool want_diff);

  void onWindowClosed(IUIAutomation* uia, uintptr_t hwnd_val);
  void clearSession(IUIAutomation* uia, std::string_view session_id);
  void pruneIdle(IUIAutomation* uia, int64_t idle_ms = 60'000);
  void detachAll(IUIAutomation* uia);
#endif

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace dsh::plugin::cua
