#pragma once

#include "base/result.h"
#include "compat/credentials.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::compat {

// 对齐 rc.4 @deepseek-ai/dsh-authorization：按凭据键注册的授权 flow 注册表。
// 每个键同时只允许一次尝试；交互（notice/prompt）随请求传入，提问只抵达发起它的界面。

struct AuthorizationMethod {
  std::string id;
  std::string label;
};

// 单向进度通知，绝不携带机密
struct AuthorizationNotice {
  std::string message;
  std::optional<std::string> url;
  std::optional<std::string> code;
};

struct AuthorizationPromptOption {
  std::string id;
  std::string label;
  std::optional<std::string> description;
};

struct AuthorizationPrompt {
  std::string kind;  // text | secret | select
  std::string message;
  std::optional<std::string> placeholder;
  std::vector<AuthorizationPromptOption> options;
  // 可选：只撤下这一条问题（不取消整个尝试）。flow 在浏览器回调先到时用它关闭落败的输入框。
  std::stop_token signal;
};

// 一个已注册 flow 对界面的公开视图
struct AuthorizationEntry {
  std::string key;
  std::string label;
  std::vector<AuthorizationMethod> methods;
  bool in_flight = false;
};

enum class AuthorizationStatus { Authorized, Cancelled };

struct AuthorizationOutcome {
  AuthorizationStatus status = AuthorizationStatus::Cancelled;
};

// 发起授权的一方实现它：notice 单向、prompt 提问（返回 nullopt 表示用户拒绝 → 尝试结算为 cancelled）
class AuthorizationInteraction {
 public:
  virtual ~AuthorizationInteraction() = default;
  virtual void notify(const AuthorizationNotice& notice) = 0;
  virtual Result<std::optional<std::string>> prompt(const AuthorizationPrompt& prompt) = 0;
};

class AuthorizationService;

// 一次尝试的会话：方法、取消信号、提交记录与和人的对话
class AuthorizationSession {
 public:
  AuthorizationSession(AuthorizationService& service, std::string key, std::string method,
                       std::stop_token signal, AuthorizationInteraction& interaction);

  const std::string& method() const noexcept { return method_; }
  std::stop_token signal() const noexcept { return signal_; }
  bool cancelled() const noexcept { return signal_.stop_requested(); }

  // 提交授权得到的记录（kind: grant 的 payload）；被取消的尝试拒绝提交
  Result<void> commit(const nlohmann::json& payload);
  void notify(const AuthorizationNotice& notice);
  Result<std::optional<std::string>> prompt(const AuthorizationPrompt& prompt);

 private:
  friend class AuthorizationService;
  AuthorizationService& service_;
  std::string key_;
  std::string method_;
  std::stop_token signal_;
  AuthorizationInteraction& interaction_;
  bool committed_ = false;
  bool declined_ = false;
};

class AuthorizationService {
 public:
  using FlowRunner = std::function<Result<void>(AuthorizationSession&)>;

  struct Flow {
    std::string key;
    std::string label;
    std::vector<AuthorizationMethod> methods;
    FlowRunner run;
  };

  explicit AuthorizationService(CredentialStore& store) : store_(store) {}

  // 每个键只允许一个 flow：重复注册返回 DUPLICATE_FLOW
  Result<void> registerFlow(Flow flow);
  // 注销 flow；仍在进行的尝试会被撤销
  void unregisterFlow(std::string_view key);
  // 注册顺序列出全部 flow
  std::vector<AuthorizationEntry> list() const;
  std::optional<AuthorizationEntry> describe(std::string_view key) const;

  // 阻塞运行一次尝试：授权成功 / 用户拒绝或撤销 → Cancelled；未提交 → NOT_COMMITTED
  Result<AuthorizationOutcome> begin(std::string_view key, std::string_view method,
                                     AuthorizationInteraction& interaction,
                                     std::stop_token caller_signal = {});
  // 撤销正在进行的尝试（供「取消」按钮使用，不需要第一次调用的 signal）
  void cancel(std::string_view key);

  using SettledListener = std::function<void(std::string_view key, std::string_view settlement)>;
  void onSettled(SettledListener listener);

 private:
  friend class AuthorizationSession;
  struct InFlight {
    std::stop_source source;
    bool committing = false;
  };

  void emitSettled(const std::string& key, std::string_view settlement);

  CredentialStore& store_;
  mutable std::mutex mutex_;
  std::vector<Flow> flows_;
  std::unordered_map<std::string, InFlight> running_;
  std::vector<SettledListener> settled_listeners_;
};

}  // namespace dsh::compat
