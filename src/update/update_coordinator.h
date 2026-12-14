#pragma once

#include "base/result.h"
#include "net/http_transport.h"
#include "update/github_release_feed.h"
#include "update/semver.h"
#include "update/update_installer.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace dsh::update {

// 与原版 DesktopUpdatePresentation['phase'] 一致的 8 阶段状态
enum class UpdatePhase : uint8_t {
  Idle,
  Checking,
  Available,
  Downloading,
  Verifying,
  Installing,
  Ready,
  Error,
};

// 与原版 DesktopUpdateFailureKind 对齐的细粒度失败原因
enum class UpdateFailureKind : uint8_t {
  None,
  Configuration,
  Check,
  CheckNetwork,
  Download,
  DownloadSpace,
  DownloadPermission,
  DownloadBusy,
  DownloadNetwork,
  Install,
  InstallNetwork,
  StopFailed,
  TasksChanged,
  TasksUnavailable,
};

enum class UpdateFailedOperation : uint8_t {
  None,
  Configuration,
  Check,
  Download,
  Install,
};

// 供 UI 订阅的不可变更新状态快照
struct UpdateSnapshot {
  UpdatePhase phase = UpdatePhase::Idle;
  UpdateChannel channel = UpdateChannel::Stable;
  bool channel_unlocked = false;
  bool channel_changing = false;
  std::string config_error;  // 空串正常；"read" | "format" | "channel" | "cleanup"
  std::string version;
  std::string tag;
  int percent = 0;           // 0..100
  uint64_t downloaded_bytes = 0;
  uint64_t total_bytes = 0;
  UpdateFailureKind failure_kind = UpdateFailureKind::None;
  UpdateFailedOperation failed_op = UpdateFailedOperation::None;
  std::string error_message;
  std::string technical_details;
  uint64_t generation = 1;   // 单调非零代际号，确保首次切渠道即可作废初始弹窗
  UpdateInstallMode install_mode = UpdateInstallMode::DevBuild;
  bool updates_enabled = false;
};

struct UpdateCoordinatorOptions {
  std::filesystem::path updates_root;    // $DSH_HOME/updates
  std::string current_version;
  UpdateChannel initial_channel = UpdateChannel::Stable;
  bool initial_unlocked = false;
  std::string initial_config_error;      // 启动时若 config.json 字段非法则挂起更新
  std::string initial_config_error_details;  // 配置文件读盘/解析失败时的技术诊断详情
  std::string mirror_url;
  UpdateInstallMode install_mode = UpdateInstallMode::DevBuild;
  std::filesystem::path target_dir;      // 当前程序安装目录
  bool enable_in_dev_build = false;      // DSH_UPDATE_ENABLE_DEV=1 时允许开发构建联调检查/下载
  int64_t startup_delay_ms = 15'000;     // 启动冷延迟，避免抢占首帧与初始化资源
  int64_t base_interval_ms = 600'000;    // 默认 10 分钟轮询间隔
  int64_t max_backoff_ms = 3'600'000;    // 失败退避上限 60 分钟
  ReleaseFeedConfig feed_override;       // 保持默认即直连 GitHub MoyuDRCC/DSH-N
};

// 原生更新编排器：单工作线程串行化队列 + 8 阶段状态机 + generation 防竞态 + 10 分钟退避调度
class UpdateCoordinator {
public:
  using StateCallback = std::function<void(const UpdateSnapshot&)>;
  using PersistChannelFn = std::function<Result<void>(UpdateChannel, bool unlocked)>;

  UpdateCoordinator(std::shared_ptr<net::IHttpTransport> transport,
                    UpdateCoordinatorOptions opts,
                    StateCallback on_state_changed);
  ~UpdateCoordinator();

  UpdateCoordinator(const UpdateCoordinator&) = delete;
  UpdateCoordinator& operator=(const UpdateCoordinator&) = delete;

  // 启动后台工作线程与定时轮询线程（应在 UI 窗口绑定完成后调用）
  void startSchedule();
  // 停止后台调度与一切在途网络任务（线程安全、可并发重复调用）
  void shutdown();

  UpdateSnapshot snapshot() const;
  // 判断当前是否存在磁盘就绪且与当前目标版本一致的安装产物（用于安装失败后重试）
  bool hasReadyStagedTarget() const;

  // 非阻塞触发更新检查（manual=false 后台静默失败，manual=true 失败显式报错且自动合并在途手动检查）
  void checkAsync(bool manual, std::function<void(const UpdateSnapshot&)> on_done = {});

  // 主窗重获前台焦点时触发节流后台检查（尊重冷启动延迟与退避周期）
  void onWindowForeground();

  // 非阻塞串行切换更新渠道：先持久化 -> 成功后递增 generation 并取消旧在途操作 -> 清理旧 staging -> 检查新渠道
  void switchChannelAsync(UpdateChannel next_channel,
                          bool unlock_nightly,
                          PersistChannelFn persist_fn,
                          std::function<void(Result<bool> /*changed*/, const UpdateSnapshot&)> on_done = {});

  // 非阻塞触发用户授权的后台流式下载与 SHA-256 校验
  void downloadAsync(std::string expected_version,
                     uint64_t expected_generation,
                     std::function<void(const UpdateSnapshot&)> on_done = {});

  // 校验就绪态（含上次安装失败保留的已就绪包）并进入 Installing，返回移交描述
  Result<PendingUpdateHandoff> beginInstallHandoff(std::string_view expected_version,
                                                   uint64_t expected_generation);

  void revertInstallingToReady(uint64_t expected_generation);
  void reportInstallFailure(UpdateFailureKind kind,
                            std::string message,
                            std::string technical_details = {});
  void reportStartupInstallFailure(const LastInstallError& err);
  void suspendConfiguration(std::string error_code, std::string technical_details = {});
  // 外部持久化阶段（如 persist_strand_ 落盘中）占用渠道切换指示，避免持久化失败前误杀在途下载
  void setChannelPersisting(bool active);
  void setMirrorUrl(std::string mirror_url);

private:
  struct PendingCommand {
    enum class Kind : uint8_t { Check, Download, SwitchChannel } kind = Kind::Check;
    bool manual = false;
    UpdateChannel next_channel = UpdateChannel::Stable;
    bool unlock_nightly = false;
    std::string expected_version;
    uint64_t expected_generation = 0;
    PersistChannelFn persist_fn;
    std::function<void(const UpdateSnapshot&)> on_state_done;
    std::function<void(Result<bool>, const UpdateSnapshot&)> on_switch_done;
  };

  void ensureWorkerStartedLocked();
  bool hasReadyStagedLocked() const noexcept;
  void notifySnapshot(const UpdateSnapshot& snap) const;
  void workerLoop(std::stop_token thread_stop);
  void scheduleLoop(std::stop_token st);
  int64_t nextScheduleDelayMsLocked() const;

  void execCheck(const PendingCommand& cmd, std::stop_token op_stop);
  void execDownload(const PendingCommand& cmd, std::stop_token op_stop);
  void execSwitchChannel(const PendingCommand& cmd, std::stop_token op_stop);

  static UpdateFailureKind classifyNetworkOrIoFailure(UpdateFailedOperation op,
                                                      const Error& err,
                                                      int os_errno = 0,
                                                      unsigned long win_err = 0) noexcept;

  std::shared_ptr<net::IHttpTransport> transport_;
  UpdateCoordinatorOptions opts_;
  GitHubReleaseFeed feed_;
  StateCallback on_state_changed_;

  mutable std::mutex mu_;
  UpdateSnapshot state_;
  std::optional<ReleaseCandidate> candidate_;
  std::filesystem::path staged_installer_path_;
  int pending_channel_switches_ = 0;
  bool channel_persisting_ = false;
  bool check_in_flight_ = false;
  std::vector<std::function<void(const UpdateSnapshot&)>> coalesced_check_cbs_;
  bool op_running_ = false;
  bool disposed_ = false;

  // 串行命令队列与在途网络取消源
  std::deque<PendingCommand> cmd_queue_;
  std::stop_source active_op_stop_;
  std::condition_variable_any worker_cv_;
  std::jthread worker_thread_;

  // 定时轮询退避状态
  int consecutive_auto_failures_ = 0;
  int64_t started_epoch_ms_ = 0;
  int64_t last_check_epoch_ms_ = 0;
  std::condition_variable_any sched_cv_;
  std::jthread sched_thread_;
};

}  // namespace dsh::update
