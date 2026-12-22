#include "compat/authorization.h"

#include <algorithm>

namespace dsh::compat {

namespace {
Error authError(const char* code, std::string message) {
  return Error::make(ErrorDomain::Credential, code, std::move(message));
}
}  // namespace

AuthorizationSession::AuthorizationSession(AuthorizationService& service, std::string key, std::string method,
                                           std::stop_token signal, AuthorizationInteraction& interaction)
    : service_(service), key_(std::move(key)), method_(std::move(method)), signal_(signal),
      interaction_(interaction) {}

Result<void> AuthorizationSession::commit(const nlohmann::json& payload) {
  {
    // 停止判定与 committing 置位必须在同一把锁内完成：
    // cancel() 也在锁内置 stop 并看 committing，避免「先判定未取消 → cancel 生效 → 仍然落盘」的交错。
    std::lock_guard<std::mutex> lock(service_.mutex_);
    if (signal_.stop_requested()) {
      return authError("CANCELLED", "authorization attempt was cancelled");
    }
    auto it = service_.running_.find(key_);
    if (it == service_.running_.end() || it->second.source.get_token() != signal_) {
      return authError("CANCELLED", "authorization attempt is no longer active");
    }
    it->second.committing = true;
  }
  // 一旦被接纳，撤销等待提交完成（对齐上游 attempt.committing 语义）
  // 载荷里带 kind:"api-key" + key 的走 api-key 记录（交互式密钥登录），其余一律作为 grant 载荷落盘。
  Result<void> wr = Result<void>::success();
  if (payload.is_object() && payload.value("kind", std::string{}) == "api-key") {
    std::optional<std::string> secret;
    if (payload.contains("key")) {
      if (!payload["key"].is_string()) return authError("INVALID_API_KEY", "api-key payload key must be a string");
      secret = payload["key"].get<std::string>();
      if (secret->empty()) return authError("INVALID_API_KEY", "api-key payload has an empty key");
    }
    CredentialStore::ApiKeyEnvMap env;
    if (payload.contains("env") && payload["env"].is_object()) {
      for (auto it = payload["env"].begin(); it != payload["env"].end(); ++it) {
        if (it.value().is_string()) env.emplace_back(it.key(), it.value().get<std::string>());
      }
    }
    wr = service_.store_.writeApiKeyRecordFields(key_, std::move(secret), env);
  } else {
    wr = service_.store_.writeGrantJsonRecord(key_, payload);
  }
  if (!wr) return wr.error();
  committed_ = true;
  return Result<void>::success();
}

void AuthorizationSession::notify(const AuthorizationNotice& notice) {
  // 单向通知：界面渲染失败不得中断尝试
  try {
    interaction_.notify(notice);
  } catch (...) {
  }
}

Result<std::optional<std::string>> AuthorizationSession::prompt(const AuthorizationPrompt& prompt) {
  // 尝试撤销时也要撤下正在等待的问题：把尝试的 stop_token 与本问题自己的 signal 合成一个
  std::stop_source combined;
  std::stop_callback on_attempt_stop(signal_, [&combined]() { combined.request_stop(); });
  std::stop_callback on_prompt_stop(prompt.signal, [&combined]() { combined.request_stop(); });
  if (signal_.stop_requested() || prompt.signal.stop_requested()) combined.request_stop();
  AuthorizationPrompt forwarded = prompt;
  forwarded.signal = combined.get_token();
  auto res = interaction_.prompt(forwarded);
  if (!res) {
    if (res.error().code == "DECLINED") declined_ = true;
    return res.error();
  }
  return res;
}

Result<void> AuthorizationService::registerFlow(Flow flow) {
  if (flow.key.empty() || flow.methods.empty() || !flow.run) {
    return authError("INVALID_FLOW", "authorization flow needs a key, at least one method and a runner");
  }
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& existing : flows_) {
    if (existing.key == flow.key) {
      return authError("DUPLICATE_FLOW",
                       "an authorization flow for \"" + flow.key + "\" is already registered");
    }
  }
  flows_.push_back(std::move(flow));
  return Result<void>::success();
}

void AuthorizationService::unregisterFlow(std::string_view key) {
  std::stop_source source;
  bool has_running = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    flows_.erase(std::remove_if(flows_.begin(), flows_.end(),
                                [&](const Flow& f) { return f.key == key; }),
                 flows_.end());
    auto it = running_.find(std::string(key));
    if (it != running_.end() && !it->second.committing) {
      source = it->second.source;
      has_running = true;
    }
  }
  if (has_running) source.request_stop();
}

std::vector<AuthorizationEntry> AuthorizationService::list() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<AuthorizationEntry> out;
  out.reserve(flows_.size());
  for (const auto& f : flows_) {
    out.push_back(AuthorizationEntry{f.key, f.label, f.methods, running_.count(f.key) > 0});
  }
  return out;
}

std::optional<AuthorizationEntry> AuthorizationService::describe(std::string_view key) const {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& f : flows_) {
    if (f.key == key) {
      return AuthorizationEntry{f.key, f.label, f.methods, running_.count(f.key) > 0};
    }
  }
  return std::nullopt;
}

void AuthorizationService::cancel(std::string_view key) {
  // 置 stop 与检查 committing 都在锁内：与 commit() 的锁内判定互斥
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = running_.find(std::string(key));
  if (it != running_.end() && !it->second.committing) {
    it->second.source.request_stop();
  }
}

void AuthorizationService::onSettled(SettledListener listener) {
  std::lock_guard<std::mutex> lock(mutex_);
  settled_listeners_.push_back(std::move(listener));
}

void AuthorizationService::emitSettled(const std::string& key, std::string_view settlement) {
  std::vector<SettledListener> listeners;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    listeners = settled_listeners_;
  }
  for (auto& l : listeners) {
    try {
      l(key, settlement);
    } catch (...) {
    }
  }
}

Result<AuthorizationOutcome> AuthorizationService::begin(std::string_view key, std::string_view method,
                                                         AuthorizationInteraction& interaction,
                                                         std::stop_token caller_signal) {
  Flow flow_copy;
  std::string method_id;
  std::stop_token token;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const Flow* found = nullptr;
    for (const auto& f : flows_) {
      if (f.key == key) { found = &f; break; }
    }
    if (found == nullptr) {
      return authError("NO_FLOW", "no authorization flow is registered for \"" + std::string(key) + "\"");
    }
    method_id = method.empty() ? found->methods.front().id : std::string(method);
    bool known = false;
    for (const auto& m : found->methods) {
      if (m.id == method_id) { known = true; break; }
    }
    if (!known) {
      return authError("UNKNOWN_METHOD", "authorization flow for \"" + std::string(key) +
                       "\" offers no method \"" + method_id + "\"");
    }
    flow_copy = *found;
    // 已提前撤销：不占用键、不运行 flow（校验仍然先行，未知键/方法照常报错）
    if (caller_signal.stop_requested()) return AuthorizationOutcome{AuthorizationStatus::Cancelled};
    // 判空与占位在同一把锁内完成（try_emplace），并发 begin 不会共用同一个尝试
    auto [slot, inserted] = running_.try_emplace(std::string(key));
    if (!inserted) {
      return authError("ALREADY_IN_FLIGHT", "an authorization attempt for \"" + std::string(key) +
                       "\" is already running");
    }
    token = slot->second.source.get_token();
  }

  // 调用方的 signal 触发时撤销本次尝试
  std::stop_callback on_caller_abort(caller_signal, [&]() { cancel(key); });

  std::string settlement = "failed";
  AuthorizationOutcome outcome;
  Result<void> flow_result = Result<void>::success();
  // 无论 flow 正常返回还是抛异常，下面的清理与 settled 广播都会执行
  try {
    AuthorizationSession session(*this, std::string(key), method_id, token, interaction);
    flow_result = flow_copy.run(session);
    const bool cancelled = token.stop_requested();
    if (cancelled || session.declined_) {
      // 人的「不」与撤销都是 cancelled 结果，不是故障（flow 的报错被这一结果吸收）
      settlement = "cancelled";
      outcome.status = AuthorizationStatus::Cancelled;
      flow_result = Result<void>::success();
    } else if (!flow_result) {
      // flow 自己失败：原样上抛（撤销/拒绝已在上面的分支处理）
      settlement = "failed";
    } else if (!session.committed_) {
      settlement = "failed";
      flow_result = authError("NOT_COMMITTED",
                               "authorization flow returned without committing a credential record");
    } else {
      // 提交必须发生在此次尝试中且记录现在仍在：重新授权时旧记录早已存在，只看存在性不够。
      // api-key 登录写的是 kind: api-key 记录，所以两种记录都要能证明它存在。
      auto current = store_.readGrantJsonRecord(key);
      bool present = current && current.value().has_value();
      if (!present) {
        auto current_key = store_.readApiKeyRecordFields(key);
        present = current_key && current_key.value().has_value();
      }
      if (!present) {
        settlement = "failed";
        flow_result = authError("NOT_COMMITTED", "the committed credential record is not present");
      } else {
        settlement = "authorized";
        outcome.status = AuthorizationStatus::Authorized;
      }
    }
  } catch (const std::exception& e) {
    settlement = "failed";
    flow_result = authError("FLOW_FAILED", std::string("authorization flow failed: ") + e.what());
  } catch (...) {
    settlement = "failed";
    flow_result = authError("FLOW_FAILED", "authorization flow threw an exception");
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    running_.erase(std::string(key));
  }
  emitSettled(std::string(key), settlement);
  if (!flow_result) return flow_result.error();
  return outcome;
}

}  // namespace dsh::compat
