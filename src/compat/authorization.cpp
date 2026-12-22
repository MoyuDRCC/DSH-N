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
  if (signal_.stop_requested()) {
    return authError("CANCELLED", "authorization attempt was cancelled");
  }
  {
    std::lock_guard<std::mutex> lock(service_.mutex_);
    auto it = service_.running_.find(key_);
    if (it == service_.running_.end() || it->second.source.get_token() != signal_) {
      return authError("CANCELLED", "authorization attempt is no longer active");
    }
    it->second.committing = true;
  }
  auto wr = service_.store_.writeGrantJsonRecord(key_, payload);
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
  auto res = interaction_.prompt(prompt);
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
  std::stop_source source;
  bool abort_it = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = running_.find(std::string(key));
    if (it != running_.end() && !it->second.committing) {
      source = it->second.source;
      abort_it = true;
    }
  }
  if (abort_it) source.request_stop();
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
    if (running_.count(std::string(key)) > 0) {
      return authError("ALREADY_IN_FLIGHT", "an authorization attempt for \"" + std::string(key) +
                       "\" is already running");
    }
    flow_copy = *found;
  }
  // 已提前撤销：不占用键、不运行 flow
  if (caller_signal.stop_requested()) return AuthorizationOutcome{AuthorizationStatus::Cancelled};

  {
    std::lock_guard<std::mutex> lock(mutex_);
    InFlight inflight;
    inflight.source = std::stop_source{};
    running_.emplace(std::string(key), std::move(inflight));
  }
  auto token = [&]() -> std::stop_token {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_.at(std::string(key)).source.get_token();
  }();

  // 调用方的 signal 触发时撤销本次尝试
  std::stop_callback on_caller_abort(caller_signal, [&]() { cancel(key); });

  std::string settlement = "failed";
  AuthorizationOutcome outcome;
  Result<void> flow_result = Result<void>::success();
  {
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
      // 提交必须发生在此次尝试中且记录现在仍在：重新授权时旧记录早已存在，只看存在性不够
      auto current = store_.readGrantJsonRecord(key);
      if (!current || !current.value().has_value()) {
        settlement = "failed";
        flow_result = authError("NOT_COMMITTED", "the committed credential record is not present");
      } else {
        settlement = "authorized";
        outcome.status = AuthorizationStatus::Authorized;
      }
    }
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
