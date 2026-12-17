#pragma once

#include "plugin/desktop/cua/cua_backend.h"
#include "plugin/desktop/cua/cua_wgc_stream.h"
#include "plugin/services/cua_service.h"

#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::plugin::cua {

// 统一运行时调度枢纽：实现 CuaAccessService，协调本机防抢占后端、隔离沙盒后端、授权策略与投屏/悬浮窗状态
class CuaRuntimeHub final : public CuaAccessService {
public:
  explicit CuaRuntimeHub(std::filesystem::path dsh_home = {});
  ~CuaRuntimeHub() override;

  void shutdown();
  void applyConfig(const CuaConfig& next);

  CuaConfig config() const { return consent_.config(); }
  CuaConsentManager& consent() { return consent_; }
  CuaUserYieldGuard& yieldGuard() { return *yield_guard_; }
  ICuaBackend& activeBackend();
  // 按已校验的配置快照定向获取后端，杜绝审批后二次读取配置引发本机/沙盒 TOCTOU 错配
  ICuaBackend& backendForMode(bool sandbox_enabled);

  bool ensureSandboxReady(std::string_view workspace_root, std::string& err_out, std::stop_token stop = {});
  bool waitWhileManualTakeover(std::stop_token stop);
  // 沙盒模式下在 PiP 点击暂停时阻塞待执行变更动作并释放远端按住键，恢复后要求模型重新观察窗口
  CuaUserYieldGuard::PauseOutcome waitIfSandboxPaused(std::string_view session_id, std::stop_token stop);

  void markSessionUsedCua(std::string_view session_id);
  void beginActionTrace(std::string_view session_id,
                        std::string_view action,
                        std::string_view app_name,
                        std::string_view win_title);
  void endActionTrace();
  void recordSessionAppAccess(std::string_view session_id, const CuaAppInfo& app);
  void recordActionMarker(double nx, double ny, std::string_view action);
  std::vector<CuaWindowActivityNotice> takeWindowActivityNotices(std::string_view session_id);

  // 宿主机侧远端 UIA 快照有效表：撤销/黑名单/断连时同步失效，杜绝异步 _clear_session 竞态越权
  uint64_t remoteSnapshotEpoch() const;
  void recordRemoteSnapshot(std::string_view session_id, std::string_view snapshot_id, uint64_t expected_epoch);
  bool isRemoteSnapshotValid(std::string_view session_id, std::string_view snapshot_id) const;
  void invalidateRemoteSnapshots(std::string_view session_id = {});

  // 轮次结束：淡出该会话边框与虚拟指针，并将该会话投屏窗口剩余寿命收口至 10s
  void onTurnEnd(std::string_view sid);
  void clearSession(std::string_view sid);

  // ---- CuaAccessService 实现 ----
  CuaEnvStatus queryEnvStatus() const override;
  bool isSessionAllowAll(std::string_view sid) const override { return consent_.isSessionAllowAll(sid); }
  void setSessionAllowAll(std::string_view sid, bool v) override { consent_.setSessionAllowAll(sid, v); }
  std::vector<CuaAppDecisionRow> listSessionDecisions(std::string_view sid) const override {
    return consent_.listSessionDecisions(sid);
  }
  void revokeApp(std::string_view sid, std::string_view app_id) override { consent_.revokeApp(sid, app_id); }
  void clearRefusal(std::string_view sid, std::string_view app_id) override { consent_.clearRefusal(sid, app_id); }
  std::vector<CuaAppDecisionRow> listSavedAppDecisions() const override;
  void resetSavedAppDecision(std::string_view app_id) override;
  void setUiNotify(std::function<void()> notify) override;

  CuaLiveSnapshot queryLiveSnapshot() const override;
  std::optional<CuaPreviewFrame> latestPreviewFrame(uint64_t after_seq) const override;
  std::vector<CuaPreviewFrame> listActivePreviewWindows() const override;
  std::vector<CuaCastTarget> listLocalCastTargets(std::string_view session_id = {}) const override;
  bool grabLocalCastFrameRgba(uintptr_t target_hwnd,
                              int max_edge_px,
                              uint64_t prev_hash,
                              bool force_convert,
                              CuaCastFrameRgba& out) override;
  void releaseLocalCastStream(uintptr_t target_hwnd) override;
  CuaCastPointerSnapshot queryCastPointer(uintptr_t target_hwnd) const override;
  void dismissLocalCastTarget(std::string_view session_id,
                              std::string_view window_id,
                              uintptr_t hwnd_val) override;
  std::vector<CuaSessionAppRow> listSessionApps(std::string_view session_id) const override;

  void requestPause() override;
  void requestResume() override;
  void requestEmergencyStop() override;
  void setManualTakeover(bool enabled) override;
  bool sendTakeoverEvent(const CuaTakeoverEvent& ev) override;
  void setPreviewStreamWanted(bool wanted) override;
  void updatePipBounds(int left, int top, int right, int bottom, bool visible) override;
  void setPipNudgeCallback(std::function<void()> on_nudge) override;
  bool startSandbox(std::string_view workspace_root, std::string* err_out) override;
  void stopSandbox() override;
  void regenerateRemoteToken() override;
  void showNativeSandboxWindow() override;
  bool pushHostClipboardToSandbox(std::string_view utf8_text, std::string* err_out) override;
  bool pullSandboxClipboardToHost(std::string& utf8_out, std::string* err_out) override;

private:
  struct TrackedSessionAppEntry {
    std::string app_id;
    std::string display_name;
    std::string exe_path;
    std::string icon_png_path;
    bool has_handle = false;
    int64_t last_used_at_ms = 0;
  };

  struct CleanupJob {
    bool clear_local = false;
    bool clear_remote = false;
    std::string sid;
  };

  void markSessionAppsInactive(std::string_view sid);
  void markAllAppsInactive();
  void enqueueAsyncCleanup(bool clear_local, bool clear_remote, std::string sid);
  void stopRevokeWorker();
  void fireUiNotify() const;

  std::filesystem::path dsh_home_;
  CuaConsentManager consent_;
  std::shared_ptr<CuaUserYieldGuard> yield_guard_;
  LocalCuaBackend local_backend_;
  RemoteCuaBackend remote_backend_;
  CuaWgcStreamManager wgc_streams_;

  mutable std::mutex state_mu_;
  std::string active_app_name_;
  std::string active_window_title_;
  std::string active_action_;
  int active_calls_ = 0;
  // 记录当前轮次中实际参与过 CUA 操作的根会话集合，隔离无关非 CUA 会话的 turn/end 不误清全局急停/暂停
  std::unordered_set<std::string> cua_active_root_sessions_;
  int64_t last_action_at_ms_ = 0;
  double last_marker_nx_ = -1.0;
  double last_marker_ny_ = -1.0;
  int64_t last_marker_ms_ = 0;
  std::string last_marker_action_;

  mutable std::mutex takeover_mu_;
  std::condition_variable takeover_cv_;
  bool manual_takeover_ = false;

  mutable std::mutex preview_mu_;
  std::atomic<uint64_t> preview_seq_{1};
  std::optional<CuaPreviewFrame> latest_preview_;
  std::vector<CuaPreviewFrame> active_previews_;
  std::vector<CuaCastTarget> local_cast_targets_;
  std::unordered_map<std::string, std::unordered_set<std::string>> dismissed_cast_windows_;

  mutable std::mutex apps_mu_;
  std::unordered_map<std::string, std::vector<TrackedSessionAppEntry>> session_apps_;

  // 宿主机侧远端 UIA 快照有效表与撤销纪元（叶锁，绝不持锁外调）
  mutable std::mutex remote_snap_mu_;
  uint64_t remote_snap_epoch_ = 0;
  std::unordered_map<std::string, std::deque<std::string>> valid_remote_snaps_;

  mutable std::mutex notify_mu_;
  std::function<void()> ui_notify_;
  std::atomic<bool> shut_down_{false};

  // 独立异步清理工作线程：确保急停与授权撤销绝不在 UI 线程上阻塞于输入互斥锁或远端 RPC
  std::mutex revoke_mu_;
  std::condition_variable revoke_cv_;
  std::deque<CleanupJob> revoke_queue_;
  bool revoke_stopping_ = false;
  std::thread revoke_worker_;
};

}  // namespace dsh::plugin::cua
