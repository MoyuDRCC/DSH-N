#pragma once

#include "base/result.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dsh::plugin {

// 中英源文对 + 可选模板参数；具体语种译文由 UI 层 i18n 目录按 (zh, en) 解析
struct LocalizedText {
  std::string zh;
  std::string en;
  // 占位符参数：文本含 {key} 时按名称替换（如 {name}、{org}、{id}）
  std::vector<std::pair<std::string, std::string>> args;

  bool empty() const noexcept { return zh.empty() && en.empty(); }
  // 不上目录时的双语直选；模板参数按 {key} 直接替换
  std::string resolve(bool english) const {
    std::string out = english ? (!en.empty() ? en : zh) : (!zh.empty() ? zh : en);
    for (const auto& [key, value] : args) {
      const std::string token = "{" + key + "}";
      for (size_t pos = 0; (pos = out.find(token, pos)) != std::string::npos; pos += value.size()) {
        out.replace(pos, token.size(), value);
      }
    }
    return out;
  }
};

// 账号统一 5 阶段展示状态机
enum class ConnectorAccountPhase : uint8_t {
  Checking = 0,
  Connecting = 1,
  Connected = 2,
  Disconnected = 3,
  Unavailable = 4,
};

enum class ConnectorButtonVariant : uint8_t {
  Primary = 0,
  Outline = 1,
  Ghost = 2,
};

enum class ConnectorAccountCommandKind : uint8_t {
  StartOp = 0,
  CancelOp = 1,
  OpenAuthUrl = 2,
};

struct ConnectorAccountConfirm {
  LocalizedText title;
  LocalizedText body;
  LocalizedText confirm_label;
};

struct ConnectorAccountButton {
  LocalizedText label;
  ConnectorButtonVariant variant = ConnectorButtonVariant::Outline;
  ConnectorAccountCommandKind command = ConnectorAccountCommandKind::StartOp;
  std::string op_kind;
  std::string url;  // OpenAuthUrl 时可选直传；为空则使用 entry.active_auth_url
  std::optional<ConnectorAccountConfirm> confirm;
};

struct ConnectorAccountNote {
  LocalizedText text;
  std::optional<ConnectorAccountButton> button;
};

struct ConnectorAccountFailure {
  LocalizedText message;
  std::vector<std::string> details;  // 非翻译诊断项（如 command_id 与 "exit 3"）
};

struct ConnectorAccountDisplay {
  ConnectorAccountPhase phase = ConnectorAccountPhase::Checking;
  LocalizedText status;
  std::optional<LocalizedText> badge;
  std::vector<ConnectorAccountButton> buttons;
  std::string connect_op;  // 激活引导弹窗点击「连接」时自动发起的操作名，为空则仅跳详情页
  std::optional<LocalizedText> detail;
  std::vector<ConnectorAccountNote> notes;
  std::optional<ConnectorAccountFailure> failure;
};

struct ConnectorAccountActivationCopy {
  LocalizedText title;
  LocalizedText body;
  LocalizedText connect;
};

struct ConnectorAccountCopy {
  LocalizedText title;
  LocalizedText hint;
  ConnectorAccountActivationCopy activation;
};

enum class ConnectorOperationOutcome : uint8_t {
  Succeeded = 0,
  Cancelled = 1,
  Failed = 2,
};

struct ConnectorOperationResult {
  std::string op_id;
  std::string op_kind;
  ConnectorOperationOutcome outcome = ConnectorOperationOutcome::Succeeded;
  std::optional<LocalizedText> notice;  // 成功时的 Toast 文案（为空时自动按操作白名单表补齐）
};

struct ConnectorAccountOperationSpec {
  std::string kind;
  std::optional<LocalizedText> notice;
};

struct ConnectorAccountEntry {
  std::string key;           // 全局唯一账号键（官方连接器为 package_name，自定义 MCP 为 "mcp:<name>"）
  std::string package_name;  // 包名（非空时全局唯一；自定义 MCP 留空）
  std::string plugin_id;     // 对应的 DSH-N 插件 ID（可选，供 findByPackage 兼容按插件 ID 查询）
  ConnectorAccountCopy copy;
  ConnectorAccountDisplay display;
  std::string active_op_id;
  std::string active_auth_url;
  std::optional<ConnectorOperationResult> latest_result;
};

struct ConnectorAccountRegistrationSpec {
  std::string key;
  std::string package_name;
  std::string plugin_id;
  ConnectorAccountCopy copy;
  std::vector<ConnectorAccountOperationSpec> operations;
  ConnectorAccountDisplay initial_display;
  std::function<Result<std::string>(std::string_view op_kind)> start_op;
  std::function<Result<void>(std::string_view op_id)> cancel_op;
  std::function<void()> refresh_idle;
};

// 统一连接器账号注册表（CLI 连接器与 MCP OAuth 连接器共用）：
// - 维护 5 阶段展示快照、操作白名单校验、授权链接安全校验与单次操作去重自动打开；
// - 严守锁序：全部外部回调（open_external_url / ui_notify / toast / source 回调）均在释放 mu_ 后执行。
class ConnectorAccountService {
public:
  // RAII 账号注册句柄：析构时幂等注销对应账号
  class Registration {
  public:
    Registration() = default;
    Registration(ConnectorAccountService* service,
                 std::shared_ptr<std::atomic<bool>> alive,
                 std::string key) noexcept;
    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;
    Registration(Registration&& other) noexcept;
    Registration& operator=(Registration&& other) noexcept;
    ~Registration();

    void reset() noexcept;
    const std::string& key() const noexcept { return key_; }
    explicit operator bool() const noexcept { return service_ != nullptr && !key_.empty(); }

  private:
    ConnectorAccountService* service_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_;
    std::string key_;
  };

  using OpenExternalUrlFn = std::function<bool(std::string_view url)>;
  // Toast 文案携带源文对与模板参数，由 UI 层按当前界面语言解析
  using ToastCallback = std::function<void(bool success, LocalizedText text)>;

  explicit ConnectorAccountService(OpenExternalUrlFn open_external_url = {});
  ~ConnectorAccountService();

  ConnectorAccountService(const ConnectorAccountService&) = delete;
  ConnectorAccountService& operator=(const ConnectorAccountService&) = delete;

  // 注册/注销账号（key 与非空 package_name 均强校验全局唯一）
  Result<Registration> registerAccount(ConnectorAccountRegistrationSpec spec);
  void unregisterAccount(std::string_view key);

  // 由底层运行时（CliAccountService / McpManagerService）推送最新快照
  void updateSnapshot(std::string_view key,
                      ConnectorAccountDisplay display,
                      std::string active_op_id = {},
                      std::string auth_url = {},
                      std::optional<ConnectorOperationResult> latest_result = std::nullopt);

  // 快照查询（线程安全）
  std::vector<ConnectorAccountEntry> listAccounts() const;
  std::optional<ConnectorAccountEntry> findByKey(std::string_view key) const;
  std::optional<ConnectorAccountEntry> findByPackage(std::string_view pkg_or_plugin_id) const;

  // 页面发起/取消操作与批量空闲刷新
  Result<std::string> startOperation(std::string_view key, std::string_view op_kind);
  Result<void> cancelOperation(std::string_view key, std::string_view op_id);
  void refreshAllIdle();

  // 安全打开授权链接（仅放行 https:// 或回环 http://）
  bool openAuthorizationUrl(std::string_view url) const;
  static bool isSafeAuthorizationUrl(std::string_view url) noexcept;

  // 宿主与 UI 回调绑定
  void setOpenExternalUrl(OpenExternalUrlFn fn);
  void setUiNotify(std::function<void()> fn);
  void setToastCallback(ToastCallback fn);

private:
  struct Record {
    ConnectorAccountEntry entry;
    std::unordered_map<std::string, std::optional<LocalizedText>> allowed_ops;
    std::function<Result<std::string>(std::string_view op_kind)> start_op;
    std::function<Result<void>(std::string_view op_id)> cancel_op;
    std::function<void()> refresh_idle;
    // 当前界面追踪的单次操作及该操作内已自动打开过的授权链接集合（防重复弹浏览器）
    std::string followed_op_id;
    std::unordered_set<std::string> opened_urls;
  };

  struct PendingEffects {
    OpenExternalUrlFn open_url_fn;
    std::string url_to_open;
    ToastCallback toast_cb;
    bool emit_toast = false;
    bool toast_success = false;
    LocalizedText toast_text;
    std::function<void()> ui_notify;
  };

  void collectFollowedEffectsLocked(Record& rec, PendingEffects& fx);
  static void dispatchEffects(const PendingEffects& fx);
  static LocalizedText actionFailedToastText();

  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
  mutable std::mutex mu_;
  OpenExternalUrlFn open_external_url_;
  std::function<void()> ui_notify_;
  ToastCallback toast_cb_;
  std::vector<std::string> order_;
  std::unordered_map<std::string, Record> records_;
};

}  // namespace dsh::plugin
