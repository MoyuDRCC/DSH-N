#pragma once

#include "plugin/desktop/cua/cua_backend.h"
#include "plugin/services/cua_service.h"

#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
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

  bool ensureSandboxReady(std::string_view workspace_root, std::string& err_out, std::stop_token stop = {});
  bool waitWhileManualTakeover(std::stop_token stop);

  void beginActionTrace(std::string_view action, std::string_view app_name, std::string_view win_title);
  void endActionTrace();
  void recordSessionAppAccess(std::string_view session_id, const CuaAppInfo& app);
  void recordActionMarker(double nx, double ny, std::string_view action);
  std::vector<CuaWindowActivityNotice> takeWindowActivityNotices(std::string_view session_id);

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

  void markSessionAppsInactive(std::string_view sid);
  void markAllAppsInactive();
  void fireUiNotify() const;

  std::filesystem::path dsh_home_;
  CuaConsentManager consent_;
  std::shared_ptr<CuaUserYieldGuard> yield_guard_;
  LocalCuaBackend local_backend_;
  RemoteCuaBackend remote_backend_;

  mutable std::mutex state_mu_;
  std::string active_app_name_;
  std::string active_window_title_;
  std::string active_action_;
  int active_calls_ = 0;
  int64_t last_action_at_ms_ = 0;
  double last_marker_nx_ = -1.0;
  double last_marker_ny_ = -1.0;
  int64_t last_marker_ms_ = 0;
  std::string last_marker_action_;

  mutable std::mutex takeover_mu_;
  std::condition_variable takeover_cv_;
  bool manual_takeover_ = false;

  mutable std::mutex preview_mu_;
  std::optional<CuaPreviewFrame> latest_preview_;
  std::vector<CuaPreviewFrame> active_previews_;
  std::vector<CuaCastTarget> local_cast_targets_;
  std::unordered_map<std::string, std::unordered_set<std::string>> dismissed_cast_windows_;

  mutable std::mutex apps_mu_;
  std::unordered_map<std::string, std::vector<TrackedSessionAppEntry>> session_apps_;

  mutable std::mutex notify_mu_;
  std::function<void()> ui_notify_;
};

}  // namespace dsh::plugin::cua
