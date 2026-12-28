#pragma once

#include "agent/agent_loop.h"
#include "agent/wakeup_driver.h"
#include "base/event_bus.h"
#include "compat/session_store.h"

#include <condition_variable>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace dsh::agent {

enum class ResidencyState : uint8_t {
  MetadataOnly,
  ColdRead,
  LiveAttached,
  BackgroundRunning,
};

struct ResidentSessionEntry {
  std::string session_id;
  ResidencyState state = ResidencyState::MetadataOnly;
  uint32_t pin_count = 0;
  compat::SessionSummary summary;
  std::wstring flight_key;
  std::optional<compat::LoadedSession> cold_log;
  std::shared_ptr<AgentLoop> live_agent;
};

// 内存有界多会话管理器：
// - 非活跃完整日志最多常驻 max_inactive_resident (默认 1) 个，超出按 LRU 回收为 MetadataOnly
// - 正在运行 Turn 的 BackgroundRunning 会话钉住不可淘汰
class SessionManager {
public:
  SessionManager(std::shared_ptr<compat::SessionStore> store,
                 std::shared_ptr<llm::ProviderRegistry> providers,
                 std::shared_ptr<ToolRegistry> tools,
                 std::shared_ptr<compat::AttachmentStore> attachments,
                 std::shared_ptr<EventBus> bus,
                 size_t max_inactive_resident = 1);

  void setRunningJobCheck(std::function<bool(std::string_view)> check);
  void setWorldResolver(SessionWorldResolver resolver);
  // worktree 插件注册的只读查询：切执行主机前判断会话当前目录是否位于记录 worktree 内。
  using ActiveWorktreeLookup = std::function<std::optional<std::string>(std::string_view)>;
  void setActiveWorktreeLookup(ActiveWorktreeLookup lookup);
  void setInteractionGate(IUserInteractionGate* gate);
  void setDefaultApprovalCallback(ApprovalCallback cb);
  void setWakeupDriver(std::weak_ptr<ISessionWakeupDriver> driver);
  std::shared_ptr<ISessionWakeupDriver> wakeupDriver() const;
  std::shared_ptr<EventBus> eventBus() const { return bus_; }
  void setDefaultAgentOptions(AgentOptions defaults);
  AgentOptions defaultAgentOptions() const;

  void pinSession(std::string_view session_id);
  void unpinSession(std::string_view session_id);

  Result<std::vector<compat::SessionSummary>> refreshSummaries();
  // 批量灌入已扫描会话摘要至内存索引，保留既有活跃会话/冷读/钉选状态
  void seedSummaries(const std::vector<compat::SessionSummary>& summaries);
  // 写入或刷新单条会话摘要至内存索引，保留既有活跃会话/冷读/钉选状态
  void upsertSummary(compat::SessionSummary summary);
  Result<compat::LoadedSession> openColdRead(const std::filesystem::path& log_path);
  Result<std::shared_ptr<AgentLoop>> attachForWrite(const std::filesystem::path& log_path,
                                                    const AgentOptions& opts);
  Result<std::shared_ptr<AgentLoop>> attachSessionById(std::string_view session_id);
  Result<std::shared_ptr<AgentLoop>> createAndAttach(const compat::SessionHeader& header,
                                                     const AgentOptions& opts,
                                                     const std::vector<compat::SessionEvent>& seed = {},
                                                     const compat::SessionCreateOptions& create_options = {});
  std::shared_ptr<AgentLoop> findLiveSession(std::string_view session_id) const;
  // 当前仍持有有效 AgentLoop 的会话数量，用于判断首启默认工作区是否可自动创建
  size_t liveSessionCount() const;
  std::optional<compat::SessionHeader> findKnownHeader(std::string_view session_id) const;
  std::optional<std::filesystem::path> findKnownLogPath(std::string_view session_id) const;
  std::vector<compat::SessionEvent> readKnownSessionEvents(std::string_view session_id) const;
  // 目录诊断专用：区分缺失/不可读/损坏日志并返回具体错误
  Result<std::vector<compat::SessionEvent>> readKnownSessionEventsChecked(std::string_view session_id) const;
  // 已结算子代理的本地运行时回收：仅当 SessionManager 是唯一持有者且空闲时摘除 live_agent
  void releaseSettledSubagent(std::string_view session_id, const AgentLoop* expected);
  std::vector<compat::SessionSummary> listChildSessions(std::string_view parent_session_id,
                                                        std::string_view origin_filter = {}) const;
  // 单次扫盘合并活跃会话构建 parent->children 邻接表，O(N) BFS 收集全部子代理后代
  std::vector<compat::SessionSummary> collectSubagentDescendants(std::string_view root_session_id) const;
  std::string resolveRootSessionId(std::string_view session_id) const;

  size_t residentCount() const;
  size_t maxInactiveResident() const noexcept { return max_inactive_resident_; }
  void evictIdleSessions();
  // 仅释放已离开且没有外部使用者的大型空闲实例。
  void releaseLargeIdleSession(const std::string& session_id);

private:
  struct LeaseFence {
    std::mutex mu;
    std::condition_variable cv;
    std::unordered_map<std::wstring, size_t> active_leases;
  };

  struct EvictedResident {
    std::string session_id;
    std::wstring flight_key;
    std::shared_ptr<AgentLoop> live_agent;
    std::optional<compat::LoadedSession> cold_log;
  };

  // 按需单会话定位磁盘摘要并回填 entries_ 索引，避免全盘扫描
  std::optional<compat::SessionSummary> lookupAndCacheSummary(std::string_view session_id) const;
  void touchLruLocked(const std::string& id);
  std::shared_ptr<AgentLoop> makeTrackedAgentLoop(const std::wstring& flight_key,
                                                  compat::SessionWriteHandle handle,
                                                  std::vector<compat::SessionEvent> initial_events,
                                                  AgentOptions resolved_opts);
  std::vector<EvictedResident> collectLruEvictionsLocked(size_t reserve = 0,
                                                         std::string_view exclude_session_id = {});
  void finishEvictionsUnlocked(std::vector<EvictedResident> evicted, bool publish_disposed);
  void handleSessionStop(const std::vector<std::string>& session_ids);
  void handleSessionDeleted(const std::vector<std::string>& session_ids);
  std::function<bool(std::string_view)> has_running_jobs_;
  std::shared_ptr<LeaseFence> lease_fence_;

  std::shared_ptr<compat::SessionStore> store_;
  std::shared_ptr<llm::ProviderRegistry> providers_;
  std::shared_ptr<ToolRegistry> tools_;
  std::shared_ptr<compat::AttachmentStore> attachments_;
  std::shared_ptr<EventBus> bus_;
  SessionWorldResolver world_resolver_;
  ActiveWorktreeLookup active_worktree_lookup_;
  IUserInteractionGate* interaction_gate_ = nullptr;
  ApprovalCallback default_approval_cb_;
  std::weak_ptr<ISessionWakeupDriver> wakeup_driver_;
  AgentOptions default_opts_;
  size_t max_inactive_resident_ = 1;

  mutable std::mutex mu_;
  std::condition_variable attach_cv_;
  std::unordered_set<std::wstring> in_flight_attaches_;
  mutable std::unordered_map<std::string, ResidentSessionEntry> entries_;
  std::list<std::string> lru_order_;  // front = 最近访问，back = 最久未访问
  dsh::Subscription session_stop_sub_;
  dsh::Subscription session_deleted_sub_;
};

}  // namespace dsh::agent
