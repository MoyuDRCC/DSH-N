#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::ui {

// 原生扩展 UI Surface 的槽位基数（首切片；chain/hoc 尚未纳入）。
enum class SlotKind { Single, List, Keyed };

const char* slotKindName(SlotKind kind) noexcept;

// 一条可序列化的槽位贡献：component 是 Surface 内置渲染器能识别的 JSON 描述符。
struct SlotEntry {
  std::string id;        // list 必填（单元格身份）；其余仅作诊断
  std::string key;       // keyed 必填（owner 下发的 entryKey）
  double priority = 0;   // 遮蔽优先级：数值越小越优先，同优先级按注册顺序
  double order = 0;      // list 排序：数值越小越靠前
  std::string plugin_id; // 贡献者身份，用于声明诊断与按插件卸载
  nlohmann::json component = nlohmann::json::object();
};

struct ResolvedEntry {
  uint64_t registration = 0;
  std::string id;
  std::string key;
  std::string plugin_id;
  double priority = 0;
  double order = 0;
  nlohmann::json component;
};

struct SlotView {
  std::string key;
  std::string owner;
  SlotKind kind = SlotKind::Single;
  uint64_t declaration_epoch = 0;
  size_t shadowed = 0; // 被更高优先级胜者遮蔽的候选条目数
  std::vector<ResolvedEntry> entries; // single 至多 1；list 按 order；keyed 每个 key 至多 1
};

// 线程安全的原生 Slot Broker：
// - declareSlot 记录槽位声明与所有者（声明生命周期 epoch 单调递增）；
// - registerEntry / unregisterEntry 维护贡献，任意变更递增 revision；
// - snapshot 解析 single/list/keyed 的胜者并输出可序列化 JSON，变更后推送监听者。
// - 变更通知串行化并按 revision 合并为最新：同一时刻只有一个最外层投递在跑，监听回调内/并发修改不会产生乱序；
// - 监听回调在触发变更的线程执行（不保证 UI 线程），需要接触 WebView2 的监听者必须自行投递到 UI 线程。
class SlotBroker {
 public:
  static constexpr int kProtocol = 1;

  bool declareSlot(std::string key, SlotKind kind, std::string owner);
  uint64_t registerEntry(std::string_view slot_key, SlotEntry entry);
  bool unregisterEntry(uint64_t registration);
  size_t unregisterPlugin(std::string_view plugin_id);

  // 结构性 epoch：强制通知所有 Surface 重建，例如插件批次切换或语言切换。
  void bumpEpoch();

  uint64_t revision() const noexcept;
  uint64_t epoch() const noexcept;
  nlohmann::json snapshot() const;

  using ChangeListener = std::function<void(const nlohmann::json& snapshot)>;
  uint64_t addChangeListener(ChangeListener listener);
  void removeChangeListener(uint64_t listener_id);

 private:
  struct StoredEntry {
    uint64_t registration = 0;
    uint64_t seq = 0;
    SlotEntry entry;
  };
  struct SlotState {
    SlotKind kind = SlotKind::Single;
    std::string owner;
    uint64_t declaration_epoch = 0;
    std::vector<StoredEntry> entries;
  };

  nlohmann::json buildSnapshotLocked() const;
  void emitChange();

  mutable std::mutex mu_;
  // 投递通道独立于状态锁：避免回调读取 snapshot() 重入死锁，同时把并发 emit 串行化。
  mutable std::recursive_mutex emit_mu_;
  bool emit_active_ = false; // guarded by emit_mu_；重入的 emit 只登记变更，由最外层循环发最新快照
  uint64_t last_notified_revision_ = 0; // guarded by emit_mu_
  std::vector<std::string> order_;
  std::unordered_map<std::string, SlotState> slots_;
  std::unordered_map<uint64_t, ChangeListener> listeners_;
  uint64_t next_registration_ = 1;
  uint64_t next_seq_ = 1;
  uint64_t next_decl_epoch_ = 1;
  uint64_t next_listener_ = 1;
  uint64_t revision_ = 0;
  uint64_t epoch_ = 1;
};

}  // namespace dsh::ui
