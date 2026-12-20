#pragma once

#include "plugin/desktop/cua/cua_backend.h"
#include "plugin/desktop/cua/cua_protocol.h"
#include "plugin/desktop/cua/cua_wgc_stream.h"
#include "plugin/services/cua_service.h"

#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::plugin::cua {

// 本机 CUA 运行时枢纽：实现 CuaAccessService 与宿主 native 控制通道，协调本地执行器、授权策略与投屏/悬浮窗状态
class CuaRuntimeHub final : public CuaAccessService, public CuaNativeControl {
public:
  explicit CuaRuntimeHub(std::filesystem::path dsh_home = {});
  ~CuaRuntimeHub() override;

  void shutdown();
  void applyConfig(const CuaConfig& next);

  CuaConfig config() const { return consent_.config(); }
  CuaConsentManager& consent() { return consent_; }
  CuaUserYieldGuard& yieldGuard() { return *yield_guard_; }
  LocalCuaBackend& backend() { return local_backend_; }

  void markSessionUsedCua(std::string_view session_id);
  void beginActionTrace(std::string_view session_id);
  void endActionTrace();
  void recordSessionAppAccess(std::string_view session_id, const CuaAppInfo& app);
  std::vector<CuaWindowActivityNotice> takeWindowActivityNotices(std::string_view session_id);

  // 轮次结束：淡出该会话边框与虚拟指针，并将该会话投屏窗口剩余寿命收口至 10s
  void onTurnEnd(std::string_view sid);
  void clearSession(std::string_view sid);
  // 独立 cua_run_code 释放：经 native releaseHeldInputs 松开仍按住的输入并返回本次释放条目，
  // 再清该会话的原生运行态；不动应用授权。
  std::vector<CuaHeldInputRow> releaseProgram(std::string_view sid);

  // ---- CuaAccessService 实现 ----
  CuaEnvStatus queryEnvStatus() const override;
  std::vector<CuaAppDecisionRow> listSessionDecisions(std::string_view sid) const override {
    return consent_.listSessionDecisions(sid);
  }
  void revokeApp(std::string_view sid, std::string_view app_id) override { consent_.revokeApp(sid, app_id); }
  void clearRefusal(std::string_view sid, std::string_view app_id) override { consent_.clearRefusal(sid, app_id); }
  std::vector<CuaAppDecisionRow> listSavedAppDecisions() const override;
  void resetSavedAppDecision(std::string_view app_id) override;
  void setUiNotify(std::function<void()> notify) override;

  // ---- native-only 控制面的 UI 侧对等入口（原版 CuaAccess / held-inputs 的 remote 方法）----
  CuaSystemPermissionState systemStatus() const override;
  std::map<std::string, std::string> applicationIcons(const std::vector<std::string>& paths) const override;
  CuaSystemPermissionState requestPermission(std::string_view permission) const override;
  CuaSystemPermissionState openPermissionSettings(std::string_view permission) const override;
  std::vector<CuaHeldInputRow> heldInputs(std::string_view session_id) const override;
  std::vector<CuaHeldInputRow> releaseHeldInputs(std::string_view session_id) override;

  // ---- CuaNativeControl（原版 NativeOnlyOperations 的宿主 native 控制面）----
  CuaNativeControlReply executeNativeControl(const nlohmann::json& request,
                                             std::string_view session_id,
                                             std::stop_token stop) override;

  bool isPreviewBlocked() const override;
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

  void updateCastPreviewBounds(const std::vector<CuaPreviewAvoidRect>& rects) override;
  void setCastPreviewNudgeCallback(std::function<void(const std::vector<uintptr_t>&, int, int)> on_nudge) override;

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
    std::string sid;
  };

  void markSessionAppsInactive(std::string_view sid);
  void markAllAppsInactive();
  void enqueueAsyncCleanup(std::string sid);
  void stopRevokeWorker();
  void fireUiNotify() const;
  // 已保存权限列表只读内存/缓存；缺失图标交给后台单线程补提取一次，完成后通知 UI 刷新
  std::string savedAppIcon(std::string_view exe_path) const;
  void iconWorkerLoop() const;
  void stopIconWorker() const;

  std::filesystem::path dsh_home_;
  CuaConsentManager consent_;
  std::shared_ptr<CuaUserYieldGuard> yield_guard_;
  LocalCuaBackend local_backend_;
  CuaWgcStreamManager wgc_streams_;

  mutable std::mutex state_mu_;
  int active_calls_ = 0;
  // 记录当前轮次中实际参与过 CUA 操作的根会话集合，隔离无关非 CUA 会话的 turn/end 不误清全局急停/暂停
  std::unordered_set<std::string> cua_active_root_sessions_;

  mutable std::mutex preview_mu_;
  std::vector<CuaCastTarget> local_cast_targets_;
  std::unordered_map<std::string, std::unordered_set<std::string>> dismissed_cast_windows_;

  mutable std::mutex apps_mu_;
  std::unordered_map<std::string, std::vector<TrackedSessionAppEntry>> session_apps_;

  mutable std::mutex notify_mu_;
  std::function<void()> ui_notify_;

  // 独立异步清理工作线程：确保急停与授权撤销绝不在 UI 线程上阻塞于输入互斥锁
  std::mutex revoke_mu_;
  std::condition_variable revoke_cv_;
  std::deque<CleanupJob> revoke_queue_;
  bool revoke_stopping_ = false;
  std::thread revoke_worker_;

  mutable std::mutex icon_mu_;
  mutable std::condition_variable icon_cv_;
  mutable std::deque<std::string> icon_queue_;
  mutable std::unordered_set<std::string> icon_requested_;
  mutable std::unordered_map<std::string, std::string> icon_paths_;
  mutable std::thread icon_worker_;
  mutable bool icon_stopping_ = false;
};

// 将 native getHeldInputs/releaseHeldInputs 的条目渲染为原版 held-inputs.ts 的 system-reminder 正文（released 控制标题/尾注）。
std::string renderCuaHeldInputsNotice(const std::vector<CuaHeldInputRow>& inputs, bool released);

}  // namespace dsh::plugin::cua
