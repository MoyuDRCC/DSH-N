#include "plugin/services/connector_account_service.h"

#include <algorithm>
#include <cctype>
#include <utility>

namespace dsh::plugin {

namespace {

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

bool isValidHostnameChar(char ch) noexcept {
  const unsigned char u = static_cast<unsigned char>(ch);
  return std::isalnum(u) != 0 || ch == '-' || ch == '.';
}

}  // namespace

ConnectorAccountService::Registration::Registration(ConnectorAccountService* service,
                                                    std::shared_ptr<std::atomic<bool>> alive,
                                                    std::string key) noexcept
    : service_(service), alive_(std::move(alive)), key_(std::move(key)) {}

ConnectorAccountService::Registration::Registration(Registration&& other) noexcept
    : service_(std::exchange(other.service_, nullptr)),
      alive_(std::move(other.alive_)),
      key_(std::move(other.key_)) {}

ConnectorAccountService::Registration& ConnectorAccountService::Registration::operator=(
    Registration&& other) noexcept {
  if (this != &other) {
    reset();
    service_ = std::exchange(other.service_, nullptr);
    alive_ = std::move(other.alive_);
    key_ = std::move(other.key_);
  }
  return *this;
}

ConnectorAccountService::Registration::~Registration() {
  reset();
}

void ConnectorAccountService::Registration::reset() noexcept {
  if (service_ != nullptr && !key_.empty()) {
    if (alive_ && alive_->load(std::memory_order_acquire)) {
      service_->unregisterAccount(key_);
    }
  }
  service_ = nullptr;
  alive_.reset();
  key_.clear();
}

ConnectorAccountService::ConnectorAccountService(OpenExternalUrlFn open_external_url)
    : open_external_url_(std::move(open_external_url)) {}

ConnectorAccountService::~ConnectorAccountService() {
  alive_->store(false, std::memory_order_release);
}

bool ConnectorAccountService::isSafeAuthorizationUrl(std::string_view url) noexcept {
  if (url.empty()) return false;
  for (unsigned char c : url) {
    if (c <= 0x20u || c == 0x7Fu) return false;
  }

  const size_t scheme_sep = url.find("://");
  if (scheme_sep == std::string_view::npos || scheme_sep == 0) return false;

  const std::string scheme = toLowerAscii(url.substr(0, scheme_sep));
  const bool is_https = (scheme == "https");
  const bool is_http = (scheme == "http");
  if (!is_https && !is_http) return false;

  const std::string_view after_scheme = url.substr(scheme_sep + 3);
  const size_t auth_end = after_scheme.find_first_of("/?#");
  const std::string_view authority =
      (auth_end == std::string_view::npos) ? after_scheme : after_scheme.substr(0, auth_end);
  // 拒绝空 authority 以及含内嵌凭据 user:pass@host 的欺骗链接
  if (authority.empty() || authority.find('@') != std::string_view::npos) return false;

  std::string_view host;
  if (authority.front() == '[') {
    const size_t close_br = authority.find(']');
    if (close_br == std::string_view::npos) return false;
    host = authority.substr(0, close_br + 1);
    const std::string_view rest = authority.substr(close_br + 1);
    if (!rest.empty()) {
      if (rest.front() != ':' || !isValidPortDigits(rest.substr(1))) return false;
    }
  } else {
    const size_t colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
      host = authority.substr(0, colon);
      if (!isValidPortDigits(authority.substr(colon + 1))) return false;
    } else {
      host = authority;
    }
    if (host.empty()) return false;
    for (char ch : host) {
      if (!isValidHostnameChar(ch)) return false;
    }
  }

  const std::string low_host = toLowerAscii(host);
  if (is_https) {
    return !low_host.empty() && low_host.front() != '.' && low_host.back() != '.';
  }
  // 明文 HTTP 严格仅放行本机回环地址
  return low_host == "127.0.0.1" || low_host == "localhost" || low_host == "[::1]";
}

std::string ConnectorAccountService::actionFailedToastText(bool english) {
  return english ? "The action did not finish. Try again." : "操作未完成，请重试";
}

void ConnectorAccountService::collectFollowedEffectsLocked(Record& rec, PendingEffects& fx) {
  if (rec.followed_op_id.empty()) return;

  // 单次操作内同一安全授权链接仅自动调用系统浏览器打开一次
  if (rec.entry.active_op_id == rec.followed_op_id && !rec.entry.active_auth_url.empty()) {
    const std::string& url = rec.entry.active_auth_url;
    if (isSafeAuthorizationUrl(url) && rec.opened_urls.insert(url).second) {
      fx.open_url_fn = open_external_url_;
      fx.url_to_open = url;
    }
  }

  // 追踪中的操作一旦结算：清理追踪态并在成功带文案时触发 Success Toast
  if (rec.entry.latest_result.has_value() &&
      rec.entry.latest_result->op_id == rec.followed_op_id) {
    const auto res = *rec.entry.latest_result;
    rec.followed_op_id.clear();
    rec.opened_urls.clear();
    if (res.outcome == ConnectorOperationOutcome::Succeeded &&
        res.notice.has_value() && !res.notice->empty()) {
      fx.toast_cb = toast_cb_;
      fx.emit_toast = true;
      fx.toast_success = true;
      fx.toast_text = res.notice->resolve(english_);
    }
  }
}

void ConnectorAccountService::dispatchEffects(const PendingEffects& fx) {
  if (fx.open_url_fn && !fx.url_to_open.empty()) {
    (void)fx.open_url_fn(fx.url_to_open);
  }
  if (fx.emit_toast && fx.toast_cb && !fx.toast_text.empty()) {
    fx.toast_cb(fx.toast_success, fx.toast_text);
  }
  if (fx.ui_notify) {
    fx.ui_notify();
  }
}

Result<ConnectorAccountService::Registration> ConnectorAccountService::registerAccount(
    ConnectorAccountRegistrationSpec spec) {
  if (spec.key.empty()) {
    return Error::make(ErrorDomain::Format, "ACCOUNT_KEY_EMPTY", "Connector account key must not be empty");
  }
  std::function<void()> ui_cb;
  std::function<void()> refresh_cb;
  const std::string key = spec.key;
  {
    std::scoped_lock lk(mu_);
    if (records_.contains(key)) {
      return Error::make(ErrorDomain::Internal, "ACCOUNT_KEY_DUPLICATE",
                         "Connector account already registered: " + key);
    }
    if (!spec.package_name.empty()) {
      for (const auto& [_, existing] : records_) {
        if (existing.entry.package_name == spec.package_name) {
          return Error::make(ErrorDomain::Internal, "ACCOUNT_PACKAGE_DUPLICATE",
                             "Package already has a registered connector account: " + spec.package_name);
        }
      }
    }

    Record rec;
    rec.entry.key = key;
    rec.entry.package_name = std::move(spec.package_name);
    rec.entry.plugin_id = std::move(spec.plugin_id);
    rec.entry.copy = std::move(spec.copy);
    rec.entry.display = std::move(spec.initial_display);
    for (auto& op : spec.operations) {
      if (!op.kind.empty()) {
        rec.allowed_ops.emplace(std::move(op.kind), std::move(op.notice));
      }
    }
    rec.start_op = std::move(spec.start_op);
    rec.cancel_op = std::move(spec.cancel_op);
    rec.refresh_idle = std::move(spec.refresh_idle);

    if (ui_notify_ && rec.refresh_idle) {
      refresh_cb = rec.refresh_idle;
    }
    order_.push_back(key);
    records_.emplace(key, std::move(rec));
    ui_cb = ui_notify_;
  }
  if (ui_cb) ui_cb();
  // 已存在 UI 观察者时立即异步发起首轮空闲检测，避免刚启用的连接器停留在 Checking 态
  if (refresh_cb) refresh_cb();
  return Registration(this, alive_, key);
}

void ConnectorAccountService::unregisterAccount(std::string_view key) {
  std::function<void()> ui_cb;
  bool removed = false;
  {
    std::scoped_lock lk(mu_);
    const std::string k(key);
    if (records_.erase(k) > 0) {
      order_.erase(std::remove(order_.begin(), order_.end(), k), order_.end());
      removed = true;
      ui_cb = ui_notify_;
    }
  }
  if (removed && ui_cb) ui_cb();
}

void ConnectorAccountService::updateSnapshot(std::string_view key,
                                             ConnectorAccountDisplay display,
                                             std::string active_op_id,
                                             std::string auth_url,
                                             std::optional<ConnectorOperationResult> latest_result) {
  PendingEffects fx;
  bool found = false;
  {
    std::scoped_lock lk(mu_);
    auto it = records_.find(std::string(key));
    if (it == records_.end()) return;
    found = true;
    Record& rec = it->second;

    if (latest_result.has_value() &&
        latest_result->outcome == ConnectorOperationOutcome::Succeeded &&
        !latest_result->notice.has_value()) {
      if (auto oit = rec.allowed_ops.find(latest_result->op_kind); oit != rec.allowed_ops.end()) {
        latest_result->notice = oit->second;
      }
    }

    rec.entry.display = std::move(display);
    rec.entry.active_op_id = std::move(active_op_id);
    rec.entry.active_auth_url = std::move(auth_url);
    rec.entry.latest_result = std::move(latest_result);

    collectFollowedEffectsLocked(rec, fx);
    fx.ui_notify = ui_notify_;
  }
  if (found) {
    dispatchEffects(fx);
  }
}

std::vector<ConnectorAccountEntry> ConnectorAccountService::listAccounts() const {
  std::scoped_lock lk(mu_);
  std::vector<ConnectorAccountEntry> out;
  out.reserve(order_.size());
  for (const auto& key : order_) {
    if (auto it = records_.find(key); it != records_.end()) {
      out.push_back(it->second.entry);
    }
  }
  return out;
}

std::optional<ConnectorAccountEntry> ConnectorAccountService::findByKey(std::string_view key) const {
  std::scoped_lock lk(mu_);
  auto it = records_.find(std::string(key));
  if (it == records_.end()) return std::nullopt;
  return it->second.entry;
}

std::optional<ConnectorAccountEntry> ConnectorAccountService::findByPackage(
    std::string_view pkg_or_plugin_id) const {
  if (pkg_or_plugin_id.empty()) return std::nullopt;
  std::scoped_lock lk(mu_);
  for (const auto& key : order_) {
    auto it = records_.find(key);
    if (it == records_.end()) continue;
    const auto& e = it->second.entry;
    if ((!e.package_name.empty() && e.package_name == pkg_or_plugin_id) ||
        (!e.plugin_id.empty() && e.plugin_id == pkg_or_plugin_id)) {
      return e;
    }
  }
  return std::nullopt;
}

Result<std::string> ConnectorAccountService::startOperation(std::string_view key,
                                                            std::string_view op_kind) {
  std::function<Result<std::string>(std::string_view)> start_fn;
  ToastCallback fail_toast_cb;
  bool english = false;
  std::optional<Error> pre_err;
  {
    std::scoped_lock lk(mu_);
    fail_toast_cb = toast_cb_;
    english = english_;
    auto it = records_.find(std::string(key));
    if (it == records_.end()) {
      pre_err = Error::make(ErrorDomain::Internal, "ACCOUNT_NOT_FOUND",
                            "Connector account is not registered: " + std::string(key));
    } else if (!it->second.allowed_ops.contains(std::string(op_kind))) {
      pre_err = Error::make(ErrorDomain::Sandbox, "ACCOUNT_OP_FORBIDDEN",
                            "Operation is not allowed for connector account: " + std::string(op_kind));
    } else if (!it->second.start_op) {
      pre_err = Error::make(ErrorDomain::Internal, "ACCOUNT_OP_UNSUPPORTED",
                            "Connector account has no start handler");
    } else {
      start_fn = it->second.start_op;
    }
  }

  if (pre_err.has_value()) {
    if (fail_toast_cb) fail_toast_cb(false, actionFailedToastText(english));
    return *pre_err;
  }

  // 在释放 mu_ 的状态下调用底层启动函数，避免与 CliAccountService / McpManagerService 形成锁反转
  auto started = start_fn(op_kind);
  if (!started) {
    ToastCallback cb;
    bool en = false;
    {
      std::scoped_lock lk(mu_);
      cb = toast_cb_;
      en = english_;
    }
    if (cb) cb(false, actionFailedToastText(en));
    return started.error();
  }

  PendingEffects fx;
  {
    std::scoped_lock lk(mu_);
    if (auto it = records_.find(std::string(key)); it != records_.end()) {
      Record& rec = it->second;
      rec.followed_op_id = started.value();
      rec.opened_urls.clear();
      // 若底层同步更新了授权链接或瞬时完成，立即补跑追踪逻辑
      collectFollowedEffectsLocked(rec, fx);
    }
  }
  dispatchEffects(fx);
  return started;
}

Result<void> ConnectorAccountService::cancelOperation(std::string_view key, std::string_view op_id) {
  std::function<Result<void>(std::string_view)> cancel_fn;
  ToastCallback fail_toast_cb;
  bool english = false;
  std::optional<Error> pre_err;
  {
    std::scoped_lock lk(mu_);
    fail_toast_cb = toast_cb_;
    english = english_;
    auto it = records_.find(std::string(key));
    if (it == records_.end()) {
      pre_err = Error::make(ErrorDomain::Internal, "ACCOUNT_NOT_FOUND",
                            "Connector account is not registered: " + std::string(key));
    } else {
      cancel_fn = it->second.cancel_op;
    }
  }

  if (pre_err.has_value()) {
    if (fail_toast_cb) fail_toast_cb(false, actionFailedToastText(english));
    return *pre_err;
  }
  if (!cancel_fn) return Result<void>::success();

  auto res = cancel_fn(op_id);
  if (!res) {
    ToastCallback cb;
    bool en = false;
    {
      std::scoped_lock lk(mu_);
      cb = toast_cb_;
      en = english_;
    }
    if (cb) cb(false, actionFailedToastText(en));
  }
  return res;
}

void ConnectorAccountService::refreshAllIdle() {
  std::vector<std::function<void()>> fns;
  {
    std::scoped_lock lk(mu_);
    fns.reserve(order_.size());
    for (const auto& key : order_) {
      auto it = records_.find(key);
      if (it == records_.end()) continue;
      if (it->second.entry.active_op_id.empty() && it->second.refresh_idle) {
        fns.push_back(it->second.refresh_idle);
      }
    }
  }
  for (const auto& fn : fns) {
    fn();
  }
}

bool ConnectorAccountService::openAuthorizationUrl(std::string_view url) const {
  if (!isSafeAuthorizationUrl(url)) return false;
  OpenExternalUrlFn fn;
  {
    std::scoped_lock lk(mu_);
    fn = open_external_url_;
  }
  return fn ? fn(url) : false;
}

void ConnectorAccountService::setOpenExternalUrl(OpenExternalUrlFn fn) {
  std::scoped_lock lk(mu_);
  open_external_url_ = std::move(fn);
}

void ConnectorAccountService::setUiNotify(std::function<void()> fn) {
  std::scoped_lock lk(mu_);
  ui_notify_ = std::move(fn);
}

void ConnectorAccountService::setToastCallback(ToastCallback fn) {
  std::scoped_lock lk(mu_);
  toast_cb_ = std::move(fn);
}

void ConnectorAccountService::setEnglish(bool english) {
  std::scoped_lock lk(mu_);
  english_ = english;
}

}  // namespace dsh::plugin
