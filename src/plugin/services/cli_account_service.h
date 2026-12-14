#pragma once

#include "agent/agent_hooks.h"
#include "base/result.h"
#include "base/thread_pool.h"
#include "plugin/services/cli_process_runner.h"
#include "plugin/services/connector_account_service.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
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

namespace dsh::plugin {

// 严格脱敏后的 CLI 命令失败诊断：仅保留逻辑命令 ID 与退出码，绝不暴露参数/输出/异常原文
struct CliCommandFailure {
  std::string command_id;
  std::optional<int> exit_code;

  // 对齐原版 failureDetails：无退出码返回 {command_id}，否则返回 {command_id, "exit <N>"}
  std::vector<std::string> toDetails() const;
};

struct CliOperationSnapshot {
  std::string id;
  std::string kind;
  std::string phase;  // 插件自定义阶段，或内置 "checking" / "cancelling"
  bool cancellable = false;
  std::string authorization_url;
};

struct CliOperationResultSnapshot {
  std::string id;
  std::string kind;
  ConnectorOperationOutcome outcome = ConnectorOperationOutcome::Succeeded;
  std::optional<CliCommandFailure> failure;
};

// 凭据无关的 CLI 账号视图（交由插件 present 映射为 ConnectorAccountDisplay）
struct CliAccountView {
  nlohmann::json account = nlohmann::json::object();
  std::optional<CliOperationSnapshot> operation;
  std::optional<CliOperationResultSnapshot> result;
};

struct CliRunCommandOptions {
  bool awaits_user = false;
  std::function<void(std::string_view line)> on_stdout_line;
  std::function<void(std::string_view line)> on_stderr_line;
};

// 插件在 perform() 期间操控当前单次操作的受控门面
class CliOperationControl {
public:
  virtual ~CliOperationControl() = default;

  // 切换操作阶段并撤回当前授权链接（操作已取消时返回 false）
  virtual bool stage(std::string_view phase) = 0;

  // 提议浏览器授权链接：强校验 HTTPS + 无内嵌凭据 + 命中 authorization_hosts（精确或子域匹配）
  virtual bool offer(std::string_view url) = 0;

  // 运行一条受控 CLI 子命令，并自动登记 { command_id, exit_code } 作为失败时的脱敏排障信息
  virtual Result<CliProcessResult> run(std::string_view command_id,
                                       const std::vector<std::string>& args,
                                       std::stop_token stop,
                                       const CliRunCommandOptions& options = {}) = 0;

  // 发布最新凭据无关账号状态并立即推送视图到 ConnectorAccountService
  virtual void publish(nlohmann::json account) = 0;
};

// 检查前前置准备（如按需下载 CLI 二进制或上游技能）
struct CliAccountPreparation {
  std::string phase = "downloading";
  nlohmann::json unprepared_account = nlohmann::json::object();
  std::function<bool()> ready;
  std::function<Result<void>(std::stop_token stop)> run;
};

// 单个 CLI 应用连接器的完整账号与上下文注册规格
struct CliAccountRegistration {
  std::string name;                  // 短名，如 "feishu"（上下文名 "<name>:cli" 全局唯一）
  std::string plugin_id;             // 对应 DSH-N 插件 ID，如 "feishu"
  std::string package_name;          // 原版包名，如 "@deepseek-ai/dsh-feishu"（账号主键，为空则回退 plugin_id）
  std::string product;               // 展示产品名，如 "Feishu" / "WeCom" / "DingTalk" / "Tencent Meeting"
  std::string program;               // CLI 程序名，如 "lark-cli" / "wecom-cli" / "dws" / "tmeet"
  std::function<std::filesystem::path()> executable_fn;  // 解析绝对可执行路径
  bool scripts = false;              // 技能是否包含按程序名调用 CLI 的脚本（决定是否追加 PATH 前缀说明）
  std::vector<std::string> authorization_hosts;          // 小写 ASCII 白名单域名（精确或子域匹配）
  std::vector<ConnectorAccountOperationSpec> operations; // 允许页面按钮发起的操作白名单及成功 Toast
  std::string check_operation = "check";                 // 空闲刷新与启动自检发起的操作名
  std::vector<std::string> cancellable_phases;           // 允许取消的阶段（"checking"/"cancelling" 永不可取消）
  nlohmann::json initial_account = nlohmann::json::object();
  std::optional<CliAccountPreparation> prepare;
  std::function<Result<void>(std::string_view op_kind,
                             CliOperationControl& control,
                             std::stop_token stop)>
      perform;
  std::function<ConnectorAccountDisplay(const CliAccountView& view)> present;
  ConnectorAccountCopy copy;
};

// CLI 账号统一托管服务：
// - 单账号操作严格串行互斥，全部阻塞执行卸载至 PluginManager 的 connector_io_pool_；
// - O(1) 非阻塞注销：同步置 retired、广播取消、摘除账号与路径上下文，子进程收尾异步完成；
// - 提供 PLUGIN_CLIS(220) 运行时路径上下文生成（Windows PowerShell / POSIX 双格式精确对齐原版）。
class CliAccountService : public std::enable_shared_from_this<CliAccountService> {
public:
  // RAII 句柄：供插件查询/发布/刷新自身账号，析构时自动执行 O(1) 非阻塞注销
  class Handle {
  public:
    Handle() = default;
    Handle(std::weak_ptr<CliAccountService> service, std::string name) noexcept;
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept;
    Handle& operator=(Handle&& other) noexcept;
    ~Handle();

    CliAccountView snapshot() const;
    void publish(nlohmann::json account);
    void refresh();
    void unregister() noexcept;
    const std::string& name() const noexcept { return name_; }
    explicit operator bool() const noexcept { return !service_.expired() && !name_.empty(); }

  private:
    std::weak_ptr<CliAccountService> service_;
    std::string name_;
  };

  CliAccountService(std::shared_ptr<ConnectorAccountService> account_svc,
                    ThreadPool* io_pool,
                    std::stop_token io_stop,
                    int64_t command_timeout_ms = CliProcessRunner::kDefaultCommandTimeoutMs);
  ~CliAccountService();

  CliAccountService(const CliAccountService&) = delete;
  CliAccountService& operator=(const CliAccountService&) = delete;

  // 注册/非阻塞注销单个 CLI 连接器账号
  Result<Handle> registerAccount(CliAccountRegistration reg);
  void unregisterAccount(std::string_view name);

  // 生成 PLUGIN_CLIS(220) 运行时上下文条目（远端宿主自动返回空列表）
  std::vector<agent::SessionBootstrapItem> buildRuntimeContextEntries(bool is_remote_host) const;

  // 停机有界收尾：退休全部账号、取消在途子进程并有界等待后台任务退出（供 PluginManager 停机钩子调用）
  void shutdown(int64_t max_wait_ms = 3'000);

  // 授权链接安全校验（严格 HTTPS + 无内嵌凭据 + 命中 allowed_hosts 或其子域）
  static bool isTrustedAuthorizationUrl(std::string_view url,
                                        const std::vector<std::string>& allowed_hosts) noexcept;

  // 生成单条 CLI 路径上下文正文（Exact Copy 对齐原版 cli-account/src/context.ts）
  static std::string formatCliPathContextText(std::string_view product,
                                              std::string_view program,
                                              const std::filesystem::path& executable,
                                              bool scripts,
                                              bool windows_shell);

private:
  struct ActiveOp {
    std::string id;
    std::string kind;
    std::string phase = "checking";
    std::string authorization_url;
    std::shared_ptr<std::stop_source> stop_src;
    bool cancelled_by_user = false;
  };

  struct AccountEntry {
    CliAccountRegistration reg;
    std::string account_key;
    std::unordered_set<std::string> cancellable_set;
    std::vector<std::string> lower_auth_hosts;

    mutable std::mutex state_mu;
    bool retired = false;
    nlohmann::json account = nlohmann::json::object();
    std::optional<ActiveOp> active;
    std::optional<CliOperationResultSnapshot> latest_result;
    ConnectorAccountService::Registration account_reg;
  };

  class ControlImpl;

  std::shared_ptr<AccountEntry> findEntry(std::string_view name) const;
  static CliAccountView snapshotEntryLocked(const AccountEntry& entry);
  ConnectorAccountDisplay presentEntryView(const AccountEntry& entry, const CliAccountView& view) const;
  void pushEntrySnapshot(const std::shared_ptr<AccountEntry>& entry, const CliAccountView& view);
  Result<std::string> startEntryOperation(const std::shared_ptr<AccountEntry>& entry, std::string_view op_kind);
  Result<void> cancelEntryOperation(const std::shared_ptr<AccountEntry>& entry, std::string_view op_id);
  void refreshEntryIdle(const std::shared_ptr<AccountEntry>& entry);
  void publishEntryAccount(const std::shared_ptr<AccountEntry>& entry, nlohmann::json account);
  void runOperationWorker(const std::shared_ptr<AccountEntry>& entry,
                          std::string op_id,
                          std::string op_kind,
                          std::shared_ptr<std::stop_source> op_stop_src);

  std::shared_ptr<ConnectorAccountService> account_svc_;
  ThreadPool* io_pool_ = nullptr;
  std::stop_token io_stop_;
  int64_t command_timeout_ms_ = CliProcessRunner::kDefaultCommandTimeoutMs;
  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);

  mutable std::mutex mu_;
  std::vector<std::string> order_;
  std::unordered_map<std::string, std::shared_ptr<AccountEntry>> entries_;

  struct ShutdownSync {
    std::mutex mu;
    std::condition_variable cv;
    size_t in_flight = 0;

    // 独立于服务生命周期的在途任务计数令牌：无论正常执行、异常还是被停机池丢弃均保证递减并唤醒
    struct Token {
      std::shared_ptr<ShutdownSync> sync;
      explicit Token(std::shared_ptr<ShutdownSync> s) : sync(std::move(s)) {
        if (sync) {
          std::scoped_lock lk(sync->mu);
          ++sync->in_flight;
        }
      }
      ~Token() {
        if (!sync) return;
        std::scoped_lock lk(sync->mu);
        if (sync->in_flight > 0 && --sync->in_flight == 0) {
          sync->cv.notify_all();
        }
      }
      Token(const Token&) = delete;
      Token& operator=(const Token&) = delete;
    };
  };

  std::shared_ptr<ShutdownSync> shutdown_sync_ = std::make_shared<ShutdownSync>();
};

}  // namespace dsh::plugin
