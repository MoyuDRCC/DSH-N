#include "plugin/services/cli_account_service.h"

#include "base/crypto.h"
#include "base/log.h"
#include "base/utf.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <utility>

namespace dsh::plugin {

namespace {

constexpr int kPluginClisContextOrder = 220;

std::string toLowerAscii(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (unsigned char c : sv) out.push_back(static_cast<char>(std::tolower(c)));
  return out;
}

bool isValidPortDigits(std::string_view port_str) noexcept {
  if (port_str.empty() || port_str.size() > 5) return false;
  int port = 0;
  for (char ch : port_str) {
    if (ch < '0' || ch > '9') return false;
    port = port * 10 + (ch - '0');
  }
  return port >= 1 && port <= 65535;
}

bool isValidHostChar(char ch) noexcept {
  const unsigned char u = static_cast<unsigned char>(ch);
  return std::isalnum(u) != 0 || ch == '-' || ch == '.';
}

// PowerShell 单引号字面量：完全不展开变量/转义，仅将单引号翻倍
std::string pwshSingleQuotedLiteral(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 4);
  out.push_back('\'');
  for (char ch : text) {
    if (ch == '\'') out.append("''");
    else out.push_back(ch);
  }
  out.push_back('\'');
  return out;
}

std::string pathToUtf8(const std::filesystem::path& p) {
#if defined(_WIN32)
  return utf::wideToUtf8(p.wstring());
#else
  return p.string();
#endif
}

}  // namespace

std::vector<std::string> CliCommandFailure::toDetails() const {
  if (!exit_code.has_value()) {
    return {command_id};
  }
  return {command_id, "exit " + std::to_string(*exit_code)};
}

// 单次操作运行期间注入 perform() 的受控执行门面
class CliAccountService::ControlImpl final : public CliOperationControl {
public:
  ControlImpl(CliAccountService* svc,
              std::shared_ptr<AccountEntry> entry,
              std::string op_id,
              std::shared_ptr<std::stop_source> op_stop_src)
      : svc_(svc),
        entry_(std::move(entry)),
        op_id_(std::move(op_id)),
        op_stop_src_(std::move(op_stop_src)) {}

  bool stage(std::string_view phase) override {
    if (op_stop_src_->stop_requested()) return false;
    CliAccountView view;
    bool ok = false;
    {
      std::scoped_lock lk(entry_->state_mu);
      if (!entry_->retired && entry_->active.has_value() && entry_->active->id == op_id_ &&
          !entry_->active->cancelled_by_user) {
        entry_->active->phase.assign(phase);
        entry_->active->authorization_url.clear();
        view = snapshotEntryLocked(*entry_);
        ok = true;
      }
    }
    if (ok) {
      svc_->pushEntrySnapshot(entry_, view);
    }
    return ok;
  }

  bool offer(std::string_view url) override {
    if (op_stop_src_->stop_requested()) return false;
    if (!CliAccountService::isTrustedAuthorizationUrl(url, entry_->lower_auth_hosts)) {
      return false;
    }
    CliAccountView view;
    bool accepted = false;
    {
      std::scoped_lock lk(entry_->state_mu);
      if (!entry_->retired && entry_->active.has_value() && entry_->active->id == op_id_ &&
          !entry_->active->cancelled_by_user) {
        entry_->active->authorization_url.assign(url);
        view = snapshotEntryLocked(*entry_);
        accepted = true;
      }
    }
    if (accepted) {
      svc_->pushEntrySnapshot(entry_, view);
    }
    return accepted;
  }

  Result<CliProcessResult> run(std::string_view command_id,
                               const std::vector<std::string>& args,
                               std::stop_token stop,
                               const CliRunCommandOptions& options) override {
    // 执行前先登记 command_id 且 exit_code 为空，确保启动失败/超时/溢出/信号中断均按脱敏契约上报
    last_failure_ = CliCommandFailure{std::string(command_id), std::nullopt};
    if (stop.stop_requested() || op_stop_src_->stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "CLI_OP_CANCELLED", "Operation cancelled");
    }

    const std::filesystem::path exe =
        entry_->reg.executable_fn ? entry_->reg.executable_fn() : std::filesystem::path{};
    if (exe.empty()) {
      return Error::make(ErrorDomain::Io, "CLI_EXECUTABLE_UNRESOLVED", "CLI executable unavailable");
    }

    std::stop_source combined;
    std::stop_callback cb_caller(stop, [&combined]() { combined.request_stop(); });
    std::stop_callback cb_op(op_stop_src_->get_token(), [&combined]() { combined.request_stop(); });

    CliProcessOptions proc_opts;
    proc_opts.executable = exe;
    proc_opts.args = args;
    proc_opts.timeout_ms = svc_->command_timeout_ms_;
    proc_opts.awaits_user = options.awaits_user;
    proc_opts.on_stdout_line = options.on_stdout_line;
    proc_opts.on_stderr_line = options.on_stderr_line;

    auto res = CliProcessRunner::run(proc_opts, combined.get_token());
    if (!res) {
      return res.error();
    }

    const auto& r = res.value();
    if (r.cancelled) {
      return Error::make(ErrorDomain::Cancelled, "CLI_OP_CANCELLED", "Command cancelled");
    }
    if (r.timed_out) {
      return Error::make(ErrorDomain::Io, "CLI_TIMEOUT", "Command timed out");
    }
    if (r.terminated_by_signal) {
      return Error::make(ErrorDomain::Io, "CLI_SIGNAL", "Command terminated by signal");
    }
    if (r.stdout_overflowed) {
      return Error::make(ErrorDomain::Format, "CLI_OUTPUT_OVERFLOW", "Command stdout exceeded 1 MiB");
    }
    if (!r.exit_code.has_value()) {
      return Error::make(ErrorDomain::Io, "CLI_NO_EXIT_CODE", "Command exited without exit code");
    }

    last_failure_ = CliCommandFailure{std::string(command_id), r.exit_code};
    return res;
  }

  void publish(nlohmann::json account) override {
    svc_->publishEntryAccount(entry_, std::move(account));
  }

  const std::optional<CliCommandFailure>& lastFailure() const noexcept { return last_failure_; }

private:
  CliAccountService* svc_ = nullptr;
  std::shared_ptr<AccountEntry> entry_;
  std::string op_id_;
  std::shared_ptr<std::stop_source> op_stop_src_;
  std::optional<CliCommandFailure> last_failure_;
};

CliAccountService::Handle::Handle(std::weak_ptr<CliAccountService> service,
                                  std::string name) noexcept
    : service_(std::move(service)), name_(std::move(name)) {}

CliAccountService::Handle::Handle(Handle&& other) noexcept
    : service_(std::move(other.service_)), name_(std::move(other.name_)) {
  other.service_.reset();
  other.name_.clear();
}

CliAccountService::Handle& CliAccountService::Handle::operator=(Handle&& other) noexcept {
  if (this != &other) {
    unregister();
    service_ = std::move(other.service_);
    name_ = std::move(other.name_);
    other.service_.reset();
    other.name_.clear();
  }
  return *this;
}

CliAccountService::Handle::~Handle() {
  unregister();
}

CliAccountView CliAccountService::Handle::snapshot() const {
  if (name_.empty()) return {};
  auto s = service_.lock();
  if (!s || !s->alive_->load(std::memory_order_acquire)) return {};
  auto entry = s->findEntry(name_);
  if (!entry) return {};
  std::scoped_lock lk(entry->state_mu);
  return snapshotEntryLocked(*entry);
}

void CliAccountService::Handle::publish(nlohmann::json account) {
  if (name_.empty()) return;
  auto s = service_.lock();
  if (!s || !s->alive_->load(std::memory_order_acquire)) return;
  if (auto entry = s->findEntry(name_)) {
    s->publishEntryAccount(entry, std::move(account));
  }
}

void CliAccountService::Handle::refresh() {
  if (name_.empty()) return;
  auto s = service_.lock();
  if (!s || !s->alive_->load(std::memory_order_acquire)) return;
  if (auto entry = s->findEntry(name_)) {
    s->refreshEntryIdle(entry);
  }
}

void CliAccountService::Handle::unregister() noexcept {
  if (!name_.empty()) {
    if (auto s = service_.lock(); s && s->alive_->load(std::memory_order_acquire)) {
      try {
        s->unregisterAccount(name_);
      } catch (...) {
      }
    }
  }
  service_.reset();
  name_.clear();
}

CliAccountService::CliAccountService(std::shared_ptr<ConnectorAccountService> account_svc,
                                     ThreadPool* io_pool,
                                     std::stop_token io_stop,
                                     int64_t command_timeout_ms)
    : account_svc_(std::move(account_svc)),
      io_pool_(io_pool),
      io_stop_(std::move(io_stop)),
      command_timeout_ms_(command_timeout_ms > 0 ? command_timeout_ms
                                                 : CliProcessRunner::kDefaultCommandTimeoutMs) {}

CliAccountService::~CliAccountService() {
  alive_->store(false, std::memory_order_release);
  shutdown(3'000);
}

bool CliAccountService::isTrustedAuthorizationUrl(
    std::string_view url,
    const std::vector<std::string>& allowed_hosts) noexcept {
  if (url.empty() || allowed_hosts.empty()) return false;
  for (unsigned char c : url) {
    if (c <= 0x20u || c == 0x7Fu) return false;
  }
  if (url.size() < 9) return false;
  if (toLowerAscii(url.substr(0, 8)) != "https://") return false;

  const std::string_view after_scheme = url.substr(8);
  const size_t auth_end = after_scheme.find_first_of("/?#");
  const std::string_view authority =
      (auth_end == std::string_view::npos) ? after_scheme : after_scheme.substr(0, auth_end);
  // 禁止空 authority、IPv6 字面量或内嵌凭据 user:pass@host
  if (authority.empty() || authority.find('@') != std::string_view::npos || authority.front() == '[') {
    return false;
  }

  std::string_view host = authority;
  if (const size_t colon = authority.rfind(':'); colon != std::string_view::npos) {
    host = authority.substr(0, colon);
    if (!isValidPortDigits(authority.substr(colon + 1))) return false;
  }
  if (host.empty() || host.front() == '.' || host.back() == '.') return false;
  for (char ch : host) {
    if (!isValidHostChar(ch)) return false;
  }

  const std::string low_host = toLowerAscii(host);
  for (const auto& allowed_raw : allowed_hosts) {
    const std::string allowed = toLowerAscii(allowed_raw);
    if (allowed.empty()) continue;
    if (low_host == allowed) return true;
    if (low_host.size() > allowed.size() + 1 &&
        low_host.ends_with(allowed) &&
        low_host[low_host.size() - allowed.size() - 1] == '.') {
      return true;
    }
  }
  return false;
}

std::string CliAccountService::formatCliPathContextText(std::string_view product,
                                                        std::string_view program,
                                                        const std::filesystem::path& executable,
                                                        bool scripts,
                                                        bool windows_shell) {
  const std::string exe_utf8 = pathToUtf8(executable);
  const std::string dir_utf8 = pathToUtf8(executable.parent_path());

  if (windows_shell) {
    std::string out = std::string(product) + " CLI: run `" + std::string(program) +
                      "` by its absolute path with the call operator, & " +
                      pwshSingleQuotedLiteral(exe_utf8) +
                      "; the bare name may resolve to another installation or to none.";
    if (scripts) {
      out.push_back('\n');
      out += "Scripts in the " + std::string(product) + " skill call `" + std::string(program) +
             "` by name; start only the commands that run them with $env:PATH = " +
             pwshSingleQuotedLiteral(dir_utf8 + ";") +
             " + $env:PATH, and never run `" + std::string(program) + "` by name yourself.";
    }
    return out;
  }

  std::string out = std::string(product) + " CLI: run `" + std::string(program) +
                    "` by its absolute path " + nlohmann::json(exe_utf8).dump() +
                    "; the bare name may resolve to another installation or to none.";
  if (scripts) {
    out.push_back('\n');
    out += "Scripts in the " + std::string(product) + " skill call `" + std::string(program) +
           "` by name; prefix only the commands that run them with PATH=" +
           nlohmann::json(dir_utf8 + ":$PATH").dump() +
           ", and never export PATH or run `" + std::string(program) + "` by name yourself.";
  }
  return out;
}

std::shared_ptr<CliAccountService::AccountEntry> CliAccountService::findEntry(
    std::string_view name) const {
  std::scoped_lock lk(mu_);
  auto it = entries_.find(std::string(name));
  return it == entries_.end() ? nullptr : it->second;
}

CliAccountView CliAccountService::snapshotEntryLocked(const AccountEntry& entry) {
  CliAccountView view;
  view.account = entry.account;
  if (entry.active.has_value()) {
    CliOperationSnapshot op;
    op.id = entry.active->id;
    op.kind = entry.active->kind;
    op.phase = entry.active->phase;
    op.cancellable = entry.cancellable_set.contains(op.phase);
    op.authorization_url = entry.active->authorization_url;
    view.operation = std::move(op);
  }
  if (entry.latest_result.has_value()) {
    view.result = entry.latest_result;
  }
  return view;
}

ConnectorAccountDisplay CliAccountService::presentEntryView(const AccountEntry& entry,
                                                            const CliAccountView& view) const {
  ConnectorAccountDisplay display = entry.reg.present ? entry.reg.present(view) : ConnectorAccountDisplay{};
  // 自动附加脱敏后的 { command_id, exit N } 排障项（对齐原版 cli-account/src/index.ts）
  if (display.failure.has_value() && view.result.has_value() && view.result->failure.has_value()) {
    display.failure->details = view.result->failure->toDetails();
  }
  return display;
}

void CliAccountService::pushEntrySnapshot(const std::shared_ptr<AccountEntry>& entry,
                                          const CliAccountView& view) {
  if (!account_svc_ || !entry) return;
  {
    std::scoped_lock lk(entry->state_mu);
    if (entry->retired) return;
  }
  ConnectorAccountDisplay display = presentEntryView(*entry, view);
  std::string active_op_id;
  std::string auth_url;
  if (view.operation.has_value()) {
    active_op_id = view.operation->id;
    auth_url = view.operation->authorization_url;
  }
  std::optional<ConnectorOperationResult> latest;
  if (view.result.has_value()) {
    ConnectorOperationResult r;
    r.op_id = view.result->id;
    r.op_kind = view.result->kind;
    r.outcome = view.result->outcome;
    latest = std::move(r);
  }
  account_svc_->updateSnapshot(entry->account_key, std::move(display),
                               std::move(active_op_id), std::move(auth_url), std::move(latest));
}

Result<CliAccountService::Handle> CliAccountService::registerAccount(CliAccountRegistration reg) {
  if (reg.name.empty()) {
    return Error::make(ErrorDomain::Format, "CLI_ACCOUNT_NAME_EMPTY", "CLI account name must not be empty");
  }
  if (!reg.perform || !reg.present) {
    return Error::make(ErrorDomain::Format, "CLI_ACCOUNT_INVALID",
                       "CLI account registration requires perform and present callbacks");
  }

  auto entry = std::make_shared<AccountEntry>();
  entry->account_key = !reg.package_name.empty()
                           ? reg.package_name
                           : (!reg.plugin_id.empty() ? reg.plugin_id : reg.name);
  for (const auto& phase : reg.cancellable_phases) {
    // checking 与 cancelling 阶段永远不可取消
    if (phase != "checking" && phase != "cancelling") {
      entry->cancellable_set.insert(phase);
    }
  }
  for (const auto& host : reg.authorization_hosts) {
    if (!host.empty()) entry->lower_auth_hosts.push_back(toLowerAscii(host));
  }
  entry->account = reg.initial_account;
  entry->reg = std::move(reg);

  const std::string name = entry->reg.name;
  {
    std::scoped_lock lk(mu_);
    if (entries_.contains(name)) {
      return Error::make(ErrorDomain::Internal, "CLI_ACCOUNT_DUPLICATE",
                         "CLI account already registered: " + name);
    }
    order_.push_back(name);
    entries_.emplace(name, entry);
  }

  if (account_svc_) {
    CliAccountView init_view;
    init_view.account = entry->account;
    ConnectorAccountRegistrationSpec acc_spec;
    acc_spec.key = entry->account_key;
    acc_spec.package_name = entry->reg.package_name;
    acc_spec.plugin_id = entry->reg.plugin_id;
    acc_spec.copy = entry->reg.copy;
    acc_spec.operations = entry->reg.operations;
    acc_spec.initial_display = presentEntryView(*entry, init_view);

    auto weak_self = weak_from_this();
    std::weak_ptr<AccountEntry> weak_entry = entry;
    acc_spec.start_op = [weak_self, weak_entry](std::string_view op_kind) -> Result<std::string> {
      auto self = weak_self.lock();
      if (!self || !self->alive_->load(std::memory_order_acquire)) {
        return Error::make(ErrorDomain::Internal, "CLI_SERVICE_STOPPED", "CliAccountService stopped");
      }
      auto e = weak_entry.lock();
      if (!e) return Error::make(ErrorDomain::Internal, "CLI_ACCOUNT_DISPOSED", "CLI account removed");
      return self->startEntryOperation(e, op_kind);
    };
    acc_spec.cancel_op = [weak_self, weak_entry](std::string_view op_id) -> Result<void> {
      auto self = weak_self.lock();
      if (!self || !self->alive_->load(std::memory_order_acquire)) return Result<void>::success();
      auto e = weak_entry.lock();
      if (!e) return Result<void>::success();
      return self->cancelEntryOperation(e, op_id);
    };
    acc_spec.refresh_idle = [weak_self, weak_entry]() {
      auto self = weak_self.lock();
      if (!self || !self->alive_->load(std::memory_order_acquire)) return;
      if (auto e = weak_entry.lock()) self->refreshEntryIdle(e);
    };

    auto acc_reg = account_svc_->registerAccount(std::move(acc_spec));
    if (!acc_reg) {
      std::scoped_lock lk(mu_);
      entries_.erase(name);
      order_.erase(std::remove(order_.begin(), order_.end(), name), order_.end());
      return acc_reg.error();
    }
    std::scoped_lock slk(entry->state_mu);
    entry->account_reg = std::move(acc_reg.value());
  }

  return Handle(weak_from_this(), name);
}

void CliAccountService::unregisterAccount(std::string_view name) {
  std::shared_ptr<AccountEntry> entry;
  {
    std::scoped_lock lk(mu_);
    const std::string k(name);
    auto it = entries_.find(k);
    if (it == entries_.end()) return;
    entry = std::move(it->second);
    entries_.erase(it);
    order_.erase(std::remove(order_.begin(), order_.end(), k), order_.end());
  }

  // O(1) 非阻塞停用：同步置 retired、摘除页面账号并广播取消，耗时子进程清理留在后台线程池异步收尾
  ConnectorAccountService::Registration doomed_reg;
  std::shared_ptr<std::stop_source> active_stop;
  {
    std::scoped_lock lk(entry->state_mu);
    entry->retired = true;
    doomed_reg = std::move(entry->account_reg);
    if (entry->active.has_value()) {
      active_stop = entry->active->stop_src;
    }
  }
  doomed_reg.reset();
  if (active_stop) {
    active_stop->request_stop();
  }
}

Result<std::string> CliAccountService::startEntryOperation(const std::shared_ptr<AccountEntry>& entry,
                                                           std::string_view op_kind) {
  if (!entry) {
    return Error::make(ErrorDomain::Internal, "CLI_ACCOUNT_DISPOSED", "CLI account removed");
  }
  if (!io_pool_) {
    return Error::make(ErrorDomain::Internal, "CLI_NO_IO_POOL", "Connector I/O pool unavailable");
  }

  const std::string op_id = crypto::randomUuidV4();
  const std::string kind_str(op_kind);
  auto op_stop_src = std::make_shared<std::stop_source>();
  CliAccountView view;
  {
    std::scoped_lock lk(entry->state_mu);
    if (entry->retired || io_stop_.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "CLI_ACCOUNT_DISPOSED", "CLI account is retired");
    }
    if (entry->active.has_value()) {
      return Error::make(ErrorDomain::LockContention, "CLI_OPERATION_IN_PROGRESS",
                         entry->reg.name + ": another account operation is in progress");
    }
    ActiveOp op;
    op.id = op_id;
    op.kind = kind_str;
    op.phase = "checking";
    op.stop_src = op_stop_src;
    entry->active = std::move(op);
    entry->latest_result.reset();
    view = snapshotEntryLocked(*entry);
  }

  pushEntrySnapshot(entry, view);

  auto token = std::make_shared<ShutdownSync::Token>(shutdown_sync_);
  auto weak_self = weak_from_this();
  io_pool_->post([weak_self, token = std::move(token), entry, op_id, kind_str, op_stop_src]() mutable {
    // self 先于 scoped_token 构造，确保任务结束时先释放计数令牌、再释放服务引用（防 UAF 与析构自等）
    auto self = weak_self.lock();
    auto scoped_token = std::move(token);
    if (!self || !self->alive_->load(std::memory_order_acquire)) return;
    self->runOperationWorker(entry, op_id, kind_str, op_stop_src);
  });

  return op_id;
}

Result<void> CliAccountService::cancelEntryOperation(const std::shared_ptr<AccountEntry>& entry,
                                                     std::string_view op_id) {
  if (!entry) return Result<void>::success();
  std::shared_ptr<std::stop_source> stop_src;
  CliAccountView view;
  bool changed = false;
  {
    std::scoped_lock lk(entry->state_mu);
    if (!entry->retired && entry->active.has_value() && entry->active->id == op_id &&
        entry->cancellable_set.contains(entry->active->phase)) {
      entry->active->cancelled_by_user = true;
      entry->active->phase = "cancelling";
      entry->active->authorization_url.clear();
      stop_src = entry->active->stop_src;
      view = snapshotEntryLocked(*entry);
      changed = true;
    }
  }
  if (stop_src) {
    stop_src->request_stop();
  }
  if (changed) {
    pushEntrySnapshot(entry, view);
  }
  return Result<void>::success();
}

void CliAccountService::refreshEntryIdle(const std::shared_ptr<AccountEntry>& entry) {
  if (!entry || io_stop_.stop_requested()) return;
  bool idle = false;
  {
    std::scoped_lock lk(entry->state_mu);
    idle = !entry->retired && !entry->active.has_value();
  }
  if (idle) {
    (void)startEntryOperation(entry, entry->reg.check_operation);
  }
}

void CliAccountService::publishEntryAccount(const std::shared_ptr<AccountEntry>& entry,
                                            nlohmann::json account) {
  if (!entry) return;
  CliAccountView view;
  bool should_push = false;
  {
    std::scoped_lock lk(entry->state_mu);
    if (!entry->retired) {
      entry->account = std::move(account);
      view = snapshotEntryLocked(*entry);
      should_push = true;
    }
  }
  if (should_push) {
    pushEntrySnapshot(entry, view);
  }
}

void CliAccountService::runOperationWorker(const std::shared_ptr<AccountEntry>& entry,
                                           std::string op_id,
                                           std::string op_kind,
                                           std::shared_ptr<std::stop_source> op_stop_src) {
  // 桥接宿主停机取消令牌到单次操作取消令牌
  std::stop_callback host_stop_bridge(io_stop_, [&op_stop_src]() { op_stop_src->request_stop(); });
  const std::stop_token op_stop = op_stop_src->get_token();

  ControlImpl control(this, entry, op_id, op_stop_src);
  bool ok = true;
  try {
    // 若注册了 prepare 且本次为 check 操作，先补齐缺失二进制或上游技能
    if (op_kind == entry->reg.check_operation && entry->reg.prepare.has_value()) {
      const auto& prep = *entry->reg.prepare;
      if (prep.ready && !prep.ready()) {
        if (!control.stage(prep.phase)) {
          ok = false;
        } else if (prep.run) {
          auto pr = prep.run(op_stop);
          if (!pr) {
            control.publish(prep.unprepared_account);
            ok = false;
          } else if (!control.stage("checking")) {
            ok = false;
          }
        }
      }
      if (ok) {
        bool was_unprepared = false;
        {
          std::scoped_lock lk(entry->state_mu);
          was_unprepared = (entry->account == prep.unprepared_account);
        }
        if (was_unprepared) {
          control.publish(entry->reg.initial_account);
        }
      }
    }

    if (ok) {
      auto res = entry->reg.perform(op_kind, control, op_stop);
      if (!res) ok = false;
    }
  } catch (...) {
    // 严格脱敏：捕获一切异常且绝不透出或打印异常正文
    ok = false;
  }

  CliAccountView final_view;
  bool should_push = false;
  std::string last_phase;
  bool user_cancelled = false;
  bool retired = false;
  {
    std::scoped_lock lk(entry->state_mu);
    retired = entry->retired;
    if (entry->active.has_value() && entry->active->id == op_id) {
      last_phase = entry->active->phase;
      user_cancelled = entry->active->cancelled_by_user;
      entry->active.reset();
    }

    ConnectorOperationOutcome outcome = ConnectorOperationOutcome::Succeeded;
    std::optional<CliCommandFailure> failure;
    if (!ok) {
      if (user_cancelled || retired || op_stop.stop_requested()) {
        outcome = ConnectorOperationOutcome::Cancelled;
      } else {
        outcome = ConnectorOperationOutcome::Failed;
        failure = control.lastFailure();
      }
    }
    if (outcome == ConnectorOperationOutcome::Failed) {
      std::string diag = entry->reg.name + ": account operation failed (kind=" + op_kind +
                         ", phase=" + last_phase;
      if (failure.has_value()) {
        diag += ", cmd=" + failure->command_id;
        if (failure->exit_code.has_value()) {
          diag += ", exit=" + std::to_string(*failure->exit_code);
        }
      }
      diag.push_back(')');
      DSH_LOG_ERROR("cli-account", diag);
    }

    CliOperationResultSnapshot result_snap;
    result_snap.id = op_id;
    result_snap.kind = op_kind;
    result_snap.outcome = outcome;
    result_snap.failure = std::move(failure);
    entry->latest_result = std::move(result_snap);

    if (!entry->retired) {
      final_view = snapshotEntryLocked(*entry);
      should_push = true;
    }
  }

  if (should_push) {
    pushEntrySnapshot(entry, final_view);
  }
}

std::vector<agent::SessionBootstrapItem> CliAccountService::buildRuntimeContextEntries(
    bool is_remote_host) const {
  if (is_remote_host) return {};

  std::vector<std::shared_ptr<AccountEntry>> snapshot_entries;
  {
    std::scoped_lock lk(mu_);
    snapshot_entries.reserve(order_.size());
    for (const auto& name : order_) {
      if (auto it = entries_.find(name); it != entries_.end()) {
        snapshot_entries.push_back(it->second);
      }
    }
  }

#if defined(_WIN32)
  constexpr bool kWindowsShell = true;
#else
  constexpr bool kWindowsShell = false;
#endif

  std::vector<agent::SessionBootstrapItem> items;
  items.reserve(snapshot_entries.size());
  for (const auto& entry : snapshot_entries) {
    if (!entry) continue;
    if (entry->reg.prepare.has_value() && entry->reg.prepare->ready && !entry->reg.prepare->ready()) {
      continue;
    }
    const std::filesystem::path exe =
        entry->reg.executable_fn ? entry->reg.executable_fn() : std::filesystem::path{};
    if (exe.empty()) continue;

    agent::SessionBootstrapItem item;
    item.kind = "runtime-context";
    item.name = entry->reg.name + ":cli";
    item.content = formatCliPathContextText(entry->reg.product, entry->reg.program, exe,
                                            entry->reg.scripts, kWindowsShell);
    item.target = agent::SessionBootstrapItem::Target::RuntimeContext;
    item.order = kPluginClisContextOrder;
    item.required = true;
    items.push_back(std::move(item));
  }
  return items;
}

void CliAccountService::shutdown(int64_t max_wait_ms) {
  alive_->store(false, std::memory_order_release);
  std::vector<std::shared_ptr<AccountEntry>> doomed;
  {
    std::scoped_lock lk(mu_);
    for (auto& [_, e] : entries_) {
      doomed.push_back(std::move(e));
    }
    entries_.clear();
    order_.clear();
  }

  for (const auto& entry : doomed) {
    if (!entry) continue;
    ConnectorAccountService::Registration acc_reg;
    std::shared_ptr<std::stop_source> active_stop;
    {
      std::scoped_lock lk(entry->state_mu);
      entry->retired = true;
      acc_reg = std::move(entry->account_reg);
      if (entry->active.has_value()) {
        active_stop = entry->active->stop_src;
      }
    }
    acc_reg.reset();
    if (active_stop) active_stop->request_stop();
  }

  std::unique_lock lk(shutdown_sync_->mu);
  if (shutdown_sync_->in_flight > 0) {
    shutdown_sync_->cv.wait_for(lk, std::chrono::milliseconds(std::max<int64_t>(0, max_wait_ms)),
                                [this]() { return shutdown_sync_->in_flight == 0; });
  }
}

}  // namespace dsh::plugin
