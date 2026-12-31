#include "plugin/builtins/cli_connector_installers.h"

#include <cctype>
#include <mutex>

namespace dsh::plugin {

namespace {

bool isAsciiSpace(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

bool isWordChar(char c) noexcept {
  const unsigned char u = static_cast<unsigned char>(c);
  return std::isalnum(u) != 0 || c == '_';
}

std::string_view trimSpacesTabs(std::string_view sv) noexcept {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
  return sv;
}

// 匹配独占一行的 https:// 授权链接（/^\s*(https:\/\/\S+)\s*$/u）
std::optional<std::string_view> matchStandaloneHttpsLine(std::string_view line) noexcept {
  while (!line.empty() && isAsciiSpace(line.front())) line.remove_prefix(1);
  while (!line.empty() && isAsciiSpace(line.back())) line.remove_suffix(1);
  if (line.size() <= 8 || !line.starts_with("https://")) return std::nullopt;
  for (char c : line) {
    if (isAsciiSpace(c)) return std::nullopt;
  }
  return line;
}

// 匹配腾讯会议 stdout 授权链接行（/^authorize url: (https:\/\/\S+)[ \t]*$/u）
std::optional<std::string_view> matchTmeetAuthorizeUrlLine(std::string_view line) noexcept {
  if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
  while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.remove_suffix(1);
  constexpr std::string_view kPrefix = "authorize url: ";
  if (!line.starts_with(kPrefix)) return std::nullopt;
  const std::string_view url = line.substr(kPrefix.size());
  if (url.size() <= 8 || !url.starts_with("https://")) return std::nullopt;
  for (char c : url) {
    if (isAsciiSpace(c)) return std::nullopt;
  }
  return url;
}

template <typename Fn>
void forEachLine(std::string_view text, Fn&& fn) {
  size_t pos = 0;
  while (pos <= text.size()) {
    const size_t nl = text.find('\n', pos);
    std::string_view line = (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    fn(line);
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
}

std::string_view accountStateOf(const CliAccountView& view) noexcept {
  if (!view.account.is_object()) return "unchecked";
  auto it = view.account.find("state");
  return (it != view.account.end() && it->is_string())
             ? std::string_view(it->get_ref<const std::string&>())
             : std::string_view("unchecked");
}

std::optional<std::string> optionalStringField(const nlohmann::json& obj, std::string_view key) {
  if (!obj.is_object()) return std::nullopt;
  auto it = obj.find(std::string(key));
  return (it != obj.end() && it->is_string()) ? std::optional<std::string>(it->get<std::string>()) : std::nullopt;
}

bool readStrictOptionalString(const nlohmann::json& obj, std::string_view key, std::optional<std::string>& out) {
  out.reset();
  auto it = obj.find(std::string(key));
  if (it == obj.end() || it->is_null()) return true;
  if (!it->is_string()) return false;
  out = it->get<std::string>();
  return true;
}

// 运行子命令并要求退出码为 0（统一收敛非零退出码错误路径）
Result<CliProcessResult> runExpectZero(CliOperationControl& control,
                                       std::string_view cmd_id,
                                       const std::vector<std::string>& args,
                                       std::stop_token stop,
                                       const CliRunCommandOptions& opts = {}) {
  auto res = control.run(cmd_id, args, stop, opts);
  if (!res) return res.error();
  if (*res->exit_code != 0) {
    return Error::make(ErrorDomain::Io, "CLI_NONZERO_EXIT",
                       std::string(cmd_id) + " exited with " + std::to_string(*res->exit_code));
  }
  return res;
}

// ---------------------------------------------------------------------------
// 公共展示原语（文案取自 4 个官方连接器）
// ---------------------------------------------------------------------------

LocalizedText defaultFailedText() { return {"操作未完成，请重试", "The action did not finish. Try again."}; }
LocalizedText connectedLabel() { return {"已连接", "Connected"}; }
LocalizedText disconnectedLabel() { return {"未连接", "Not connected"}; }
LocalizedText checkingConnLabel() { return {"正在检查连接", "Checking connection"}; }
LocalizedText unavailConnLabel() { return {"暂时无法确认登录状态", "Cannot confirm sign-in right now"}; }
LocalizedText keptSignInDetail() { return {"已保留现有登录，可以稍后重试。", "The existing sign-in is kept. Try again later."}; }

ConnectorAccountButton cancelBtn() {
  return {{"取消", "Cancel"}, ConnectorButtonVariant::Ghost, ConnectorAccountCommandKind::CancelOp, {}, {}, std::nullopt};
}

ConnectorAccountButton openBtn(LocalizedText label, const std::string& url) {
  return {std::move(label), ConnectorButtonVariant::Primary, ConnectorAccountCommandKind::OpenAuthUrl, {}, url, std::nullopt};
}

ConnectorAccountButton startBtn(LocalizedText label, std::string op,
                                ConnectorButtonVariant variant = ConnectorButtonVariant::Outline,
                                std::optional<ConnectorAccountConfirm> confirm = std::nullopt) {
  return {std::move(label), variant, ConnectorAccountCommandKind::StartOp, std::move(op), {}, std::move(confirm)};
}

ConnectorAccountDisplay checkingDisplay(LocalizedText status, bool cancellable) {
  ConnectorAccountDisplay d;
  d.phase = ConnectorAccountPhase::Checking;
  d.status = std::move(status);
  if (cancellable) d.buttons.push_back(cancelBtn());
  return d;
}

ConnectorAccountDisplay unavailableDisplay(LocalizedText status, LocalizedText detail,
                                           std::vector<ConnectorAccountNote> notes,
                                           std::optional<ConnectorAccountFailure> failure) {
  return {ConnectorAccountPhase::Unavailable, std::move(status), LocalizedText{"待确认", "Unconfirmed"},
          {startBtn({"重试", "Retry"}, "check")}, {}, std::move(detail), std::move(notes), std::move(failure)};
}

ConnectorAccountDisplay disconnectedDisplay(LocalizedText status, LocalizedText badge, LocalizedText btn_label,
                                            std::string op_kind, LocalizedText detail,
                                            std::vector<ConnectorAccountNote> notes,
                                            std::optional<ConnectorAccountFailure> failure) {
  return {ConnectorAccountPhase::Disconnected, std::move(status), std::move(badge),
          {startBtn(std::move(btn_label), op_kind, ConnectorButtonVariant::Primary)},
          std::move(op_kind), std::move(detail), std::move(notes), std::move(failure)};
}

std::optional<ConnectorAccountFailure> failureFromResult(const CliAccountView& view,
                                                         std::string_view special_kind = {},
                                                         LocalizedText special_msg = {}) {
  if (!view.result.has_value() || view.result->outcome != ConnectorOperationOutcome::Failed) return std::nullopt;
  const bool use_special = !special_kind.empty() && view.result->kind == special_kind;
  return ConnectorAccountFailure{use_special ? std::move(special_msg) : defaultFailedText(), {}};
}

// 钉钉与腾讯会议共享的“登录 / 退出”展示数据表与呈现逻辑
struct SignInOutPresenterCopy {
  LocalizedText step_downloading;
  LocalizedText step_authorizing;
  LocalizedText open_label;
  LocalizedText detail_authorizing;
  LocalizedText detail_missing;
  LocalizedText detail_disconnected;
  LocalizedText action_connect;
  LocalizedText sign_out_title;
  LocalizedText sign_out_body;
  std::string_view special_fail_kind;
  LocalizedText special_fail_msg;
  bool allow_add_account = false;
  bool support_unverified = false;
};

ConnectorAccountDisplay presentSignInOutCli(const CliAccountView& view,
                                            const SignInOutPresenterCopy& c,
                                            LocalizedText connected_detail) {
  if (view.operation.has_value()) {
    const auto& op = *view.operation;
    if (op.kind == "check") {
      return checkingDisplay(op.phase == "downloading" ? c.step_downloading : checkingConnLabel(), op.cancellable);
    }
    ConnectorAccountDisplay d;
    d.phase = ConnectorAccountPhase::Connecting;
    d.badge = LocalizedText{"连接中", "Connecting"};
    const bool is_sign_out = (op.kind == "sign-out");
    const bool authorizing = (!is_sign_out && op.phase == "authorizing" && !op.authorization_url.empty());
    d.status = is_sign_out ? LocalizedText{"正在退出登录", "Signing out"}
                           : (op.phase == "authorizing" ? c.step_authorizing : LocalizedText{"正在连接", "Connecting"});
    if (authorizing) {
      d.buttons.push_back(openBtn(c.open_label, op.authorization_url));
      d.detail = c.detail_authorizing;
    }
    if (op.cancellable) d.buttons.push_back(cancelBtn());
    return d;
  }

  auto failure = failureFromResult(view, c.special_fail_kind, c.special_fail_msg);
  const std::string_view state = accountStateOf(view);
  if (state == "unchecked") {
    return failure.has_value() ? unavailableDisplay(unavailConnLabel(), keptSignInDetail(), {}, std::move(failure))
                               : checkingDisplay(checkingConnLabel(), false);
  }
  if (state == "not-installed") return unavailableDisplay(unavailConnLabel(), c.detail_missing, {}, std::move(failure));
  if (c.support_unverified && state == "unverified") {
    return unavailableDisplay(unavailConnLabel(), keptSignInDetail(), {}, std::move(failure));
  }
  if (state == "signed-out") {
    return disconnectedDisplay(disconnectedLabel(), disconnectedLabel(), c.action_connect, "sign-in",
                               c.detail_disconnected, {}, std::move(failure));
  }

  std::vector<ConnectorAccountButton> btns;
  if (c.allow_add_account) btns.push_back(startBtn({"登录其他组织", "Sign in to another organization"}, "sign-in"));
  btns.push_back(startBtn({"退出登录", "Sign out"}, "sign-out", ConnectorButtonVariant::Outline,
                          ConnectorAccountConfirm{c.sign_out_title, c.sign_out_body, {"退出登录", "Sign out"}}));
  return {ConnectorAccountPhase::Connected, connectedLabel(), connectedLabel(), std::move(btns),
          {}, std::move(connected_detail), {}, std::move(failure)};
}

// ---------------------------------------------------------------------------
// 1. 飞书（lark-cli）账号操作
// ---------------------------------------------------------------------------

struct FeishuCheckResult {
  std::string state;
  std::optional<std::string> open_id;
};

Result<FeishuCheckResult> feishuCheck(CliOperationControl& control, std::stop_token stop) {
  auto res = control.run("auth-status", {"auth", "status", "--verify", "--json"}, stop);
  if (!res) return res.error();

  if (*res->exit_code != 0) {
    auto err = nlohmann::json::parse(res->stderr_text, nullptr, false);
    const bool not_configured =
        err.is_object() && err.contains("ok") && err["ok"].is_boolean() && !err["ok"].get<bool>() &&
        err.contains("error") && err["error"].is_object() &&
        optionalStringField(err["error"], "subtype") == "not_configured";
    if (!not_configured) return Error::make(ErrorDomain::Io, "FEISHU_AUTH_STATUS_FAILED", "feishu: auth status failed");
    control.publish(nlohmann::json{{"state", "unconfigured"}});
    return FeishuCheckResult{"unconfigured", std::nullopt};
  }

  auto status = nlohmann::json::parse(res->stdout_text, nullptr, false);
  const auto app_id = optionalStringField(status, "appId");
  if (!app_id.has_value() || app_id->empty() ||
      !status.contains("identities") || !status["identities"].is_object() ||
      !status["identities"].contains("user") || !status["identities"]["user"].is_object()) {
    return Error::make(ErrorDomain::Format, "FEISHU_STATUS_INVALID", "feishu: invalid auth status JSON");
  }

  const auto& user = status["identities"]["user"];
  const auto user_status = optionalStringField(user, "status");
  if (!user_status.has_value() || !user.contains("available") || !user["available"].is_boolean()) {
    return Error::make(ErrorDomain::Format, "FEISHU_USER_INVALID", "feishu: invalid user status JSON");
  }

  bool verified = false;
  if (auto vit = user.find("verified"); vit != user.end() && !vit->is_null()) {
    if (!vit->is_boolean()) return Error::make(ErrorDomain::Format, "FEISHU_VERIFIED_INVALID", "invalid verified");
    verified = vit->get<bool>();
  }
  std::optional<std::string> user_name, open_id;
  if (!readStrictOptionalString(user, "userName", user_name) ||
      !readStrictOptionalString(user, "openId", open_id)) {
    return Error::make(ErrorDomain::Format, "FEISHU_USER_FIELD_INVALID", "feishu: invalid user field");
  }

  nlohmann::json account = {{"appId", *app_id}};
  if (user["available"].get<bool>() && verified) {
    account["state"] = "connected";
    if (user_name.has_value()) account["userName"] = *user_name;
  } else {
    const bool signed_out =
        (*user_status == "missing" || *user_status == "not_configured" || *user_status == "needs_refresh");
    account["state"] = signed_out ? "signed-out" : "unverified";
  }

  const std::string st = account["state"].get<std::string>();
  control.publish(std::move(account));
  return FeishuCheckResult{st, std::move(open_id)};
}

Result<void> feishuPerform(std::string_view op_kind, CliOperationControl& control, std::stop_token stop) {
  if (op_kind == "check") {
    auto r = feishuCheck(control, stop);
    return r ? Result<void>::success() : Result<void>(r.error());
  }
  if (op_kind == "link-app") {
    control.stage("configuring");
    bool offered = false;
    CliRunCommandOptions opts;
    opts.awaits_user = true;
    opts.on_stderr_line = [&](std::string_view line) {
      if (!offered) {
        if (auto url = matchStandaloneHttpsLine(line)) offered = control.offer(*url);
      }
    };
    if (auto r = runExpectZero(control, "config-init", {"config", "init", "--new"}, stop, opts); !r) return r.error();
    control.stage("checking");
    auto chk = feishuCheck(control, stop);
    if (!chk) return chk.error();
    if (chk->state == "unconfigured") return Error::make(ErrorDomain::Io, "FEISHU_NO_APP", "feishu: no app linked");
    return Result<void>::success();
  }
  if (op_kind == "sign-in") {
    control.stage("authorizing");
    std::optional<std::string> complete_open_id;
    bool complete_has_missing = false;
    bool bad_json_line = false;

    CliRunCommandOptions opts;
    opts.awaits_user = true;
    opts.on_stdout_line = [&](std::string_view line) {
      if (line.empty() || line.front() != '{') return;
      auto ev = nlohmann::json::parse(line, nullptr, false);
      if (!ev.is_object()) {
        bad_json_line = true;
        return;
      }
      const auto ev_name = optionalStringField(ev, "event");
      if (ev_name == "device_authorization") {
        if (auto uri = optionalStringField(ev, "verification_uri_complete")) (void)control.offer(*uri);
      } else if (ev_name == "authorization_complete") {
        const auto uid = optionalStringField(ev, "user_open_id");
        auto mit = ev.find("missing");
        if (uid.has_value() && !uid->empty() && mit != ev.end() && mit->is_array()) {
          bool all_str = true;
          for (const auto& item : *mit) all_str &= item.is_string();
          if (all_str) {
            complete_open_id = *uid;
            complete_has_missing = !mit->empty();
          }
        }
      }
    };

    auto login = control.run("auth-login", {"auth", "login", "--json"}, stop, opts);
    if (!login) return login.error();
    // 退出码 3 且 missing 非空表示完成授权但缺失部分可选权限，放行进入核验阶段
    const bool exit_ok = (*login->exit_code == 0) || (*login->exit_code == 3 && complete_has_missing);
    if (bad_json_line || !complete_open_id.has_value() || !exit_ok) {
      return Error::make(ErrorDomain::Io, "FEISHU_LOGIN_INCOMPLETE", "feishu: auth login did not complete");
    }
    control.stage("verifying");
    auto found = feishuCheck(control, stop);
    if (!found) return found.error();
    if (found->state != "connected" || found->open_id != complete_open_id) {
      return Error::make(ErrorDomain::Io, "FEISHU_SIGNIN_UNVERIFIED", "feishu: sign-in did not verify");
    }
    return Result<void>::success();
  }
  if (op_kind == "sign-out") {
    control.stage("signing-out");
    if (auto r = runExpectZero(control, "auth-logout", {"auth", "logout", "--json"}, stop); !r) return r.error();
    auto chk = feishuCheck(control, stop);
    return chk ? Result<void>::success() : Result<void>(chk.error());
  }
  return Error::make(ErrorDomain::Format, "FEISHU_UNKNOWN_OP", "Unknown Feishu operation");
}

std::vector<ConnectorAccountNote> feishuAppNotes(const std::string& app_id) {
  ConnectorAccountConfirm confirm{
      {"更换飞书应用？", "Change the Feishu app?"},
      {"将打开飞书页面，新建或选择一个应用。这台电脑上飞书 CLI 的配置会替换为这个应用，终端里的 lark-cli 也一样；更换后需要重新登录飞书账号。",
       "A Feishu page opens where you create or choose an app. The Feishu CLI on this computer, including lark-cli in its terminal, is then configured with that app only, and you sign in to Feishu again."},
      {"更换应用", "Change app"}};
  return {ConnectorAccountNote{
      {"飞书应用：{id}", "Feishu app: {id}", {{"id", app_id}}},
      startBtn({"更换应用", "Change app"}, "link-app", ConnectorButtonVariant::Ghost, std::move(confirm))}};
}

// ---------------------------------------------------------------------------
// 2. 企业微信（wecom-cli）账号操作
// ---------------------------------------------------------------------------

Result<std::string> wecomCheck(CliOperationControl& control, std::stop_token stop) {
  auto res = runExpectZero(control, "auth-status", {"auth", "show"}, stop);
  if (!res) return res.error();

  std::string state, bot_id;
  forEachLine(res->stdout_text, [&](std::string_view line) {
    if (state.empty() && line.starts_with("Status:")) {
      const std::string_view val = trimSpacesTabs(line.substr(7));
      if (val == "authorized" || val == "unauthorized") state = std::string(val);
    } else if (bot_id.empty() && line.starts_with("Bot ID:")) {
      const std::string_view val = trimSpacesTabs(line.substr(7));
      bool valid = !val.empty();
      for (char c : val) valid &= !isAsciiSpace(c);
      if (valid) bot_id = std::string(val);
    }
  });
  if (state.empty()) return Error::make(ErrorDomain::Format, "WECOM_STATUS_UNKNOWN", "wecom: unknown auth show output");

  nlohmann::json account = {{"state", state}};
  if (state == "authorized" && !bot_id.empty()) account["botId"] = bot_id;
  control.publish(std::move(account));
  return state;
}

Result<void> wecomPerform(std::string_view op_kind, CliOperationControl& control, std::stop_token stop) {
  if (op_kind == "check") {
    auto r = wecomCheck(control, stop);
    return r ? Result<void>::success() : Result<void>(r.error());
  }
  if (op_kind == "connect") {
    control.stage("authorizing");
    CliRunCommandOptions opts;
    opts.awaits_user = true;
    opts.on_stdout_line = [&](std::string_view line) {
      if (auto url = matchStandaloneHttpsLine(line)) (void)control.offer(*url);
    };
    if (auto r = runExpectZero(control, "auth-init", {"auth", "init", "--noninteractive", "--no-browser"}, stop, opts); !r) {
      return r.error();
    }
    control.stage("checking");
    auto st = wecomCheck(control, stop);
    if (!st) return st.error();
    if (*st != "authorized") return Error::make(ErrorDomain::Io, "WECOM_NOT_AUTHORIZED", "wecom: not authorized");
    return Result<void>::success();
  }
  return Error::make(ErrorDomain::Format, "WECOM_UNKNOWN_OP", "Unknown WeCom operation");
}

// ---------------------------------------------------------------------------
// 3. 钉钉（dws）账号操作
// ---------------------------------------------------------------------------

bool isDingtalkInconclusiveReason(std::string_view r) noexcept {
  return r == "local_state_requires_repair" || r == "local_state_unreadable" ||
         r == "ciphertext_key_mismatch" || r == "dek_missing" || r == "keychain_unavailable";
}

struct DingtalkSessionState {
  std::mutex mu;
  std::optional<std::string> profile;  // "<corp_id>:<user_id>" 仅驻留内存闭包，不透出到 UI
};

Result<std::string> dingtalkCheck(const std::shared_ptr<DingtalkSessionState>& session,
                                  CliOperationControl& control,
                                  std::stop_token stop) {
  auto res = runExpectZero(control, "auth-status", {"auth", "status", "--format", "json"}, stop);
  if (!res) return res.error();

  auto status = nlohmann::json::parse(res->stdout_text, nullptr, false);
  if (!status.is_object() || !status.contains("authenticated") || !status["authenticated"].is_boolean()) {
    return Error::make(ErrorDomain::Format, "DINGTALK_STATUS_INVALID", "dingtalk: invalid auth status JSON");
  }
  std::optional<std::string> reason, user_name, corp_name, corp_id, user_id;
  if (!readStrictOptionalString(status, "reason", reason) ||
      !readStrictOptionalString(status, "user_name", user_name) ||
      !readStrictOptionalString(status, "corp_name", corp_name) ||
      !readStrictOptionalString(status, "corp_id", corp_id) ||
      !readStrictOptionalString(status, "user_id", user_id)) {
    return Error::make(ErrorDomain::Format, "DINGTALK_STATUS_FIELD_INVALID", "dingtalk: invalid status field");
  }

  nlohmann::json account = nlohmann::json::object();
  std::optional<std::string> next_profile;
  if (!status["authenticated"].get<bool>()) {
    account["state"] = (reason.has_value() && isDingtalkInconclusiveReason(*reason)) ? "unverified" : "signed-out";
  } else {
    account["state"] = "connected";
    if (user_name.has_value()) account["userName"] = *user_name;
    if (corp_name.has_value()) account["corpName"] = *corp_name;
    if (corp_id.has_value() && user_id.has_value()) next_profile = *corp_id + ":" + *user_id;
  }

  {
    std::scoped_lock lk(session->mu);
    session->profile = std::move(next_profile);
  }
  const std::string st = account["state"].get<std::string>();
  control.publish(std::move(account));
  return st;
}

Result<void> dingtalkPerform(const std::shared_ptr<DingtalkSessionState>& session,
                             std::string_view op_kind,
                             CliOperationControl& control,
                             std::stop_token stop) {
  if (op_kind == "check") {
    auto r = dingtalkCheck(session, control, stop);
    return r ? Result<void>::success() : Result<void>(r.error());
  }
  if (op_kind == "sign-in") {
    control.stage("authorizing");
    CliRunCommandOptions opts;
    opts.awaits_user = true;
    opts.on_stderr_line = [&](std::string_view line) {
      if (auto url = matchStandaloneHttpsLine(line)) (void)control.offer(*url);
    };
    if (auto r = runExpectZero(control, "auth-login", {"auth", "login", "--no-browser", "--format", "json"}, stop, opts); !r) {
      return r.error();
    }
    control.stage("checking");
    auto st = dingtalkCheck(session, control, stop);
    if (!st) return st.error();
    if (*st != "connected") return Error::make(ErrorDomain::Io, "DINGTALK_LOGIN_UNVERIFIED", "dingtalk: not connected");
    return Result<void>::success();
  }
  if (op_kind == "sign-out") {
    std::optional<std::string> profile;
    {
      std::scoped_lock lk(session->mu);
      profile = session->profile;
    }
    if (!profile.has_value()) {
      return Error::make(ErrorDomain::Io, "DINGTALK_NO_PROFILE", "dingtalk: no signed-in account to sign out");
    }
    control.stage("signing-out");
    if (auto r = runExpectZero(control, "auth-logout", {"auth", "logout", "--profile", *profile}, stop); !r) {
      return r.error();
    }
    auto post = dingtalkCheck(session, control, stop);
    return post ? Result<void>::success() : Result<void>(post.error());
  }
  return Error::make(ErrorDomain::Format, "DINGTALK_UNKNOWN_OP", "Unknown DingTalk operation");
}

// ---------------------------------------------------------------------------
// 4. 腾讯会议（tmeet）账号操作
// ---------------------------------------------------------------------------

// 解析 tmeet auth status 文本输出（按 4 条多行正则判定规则）
std::optional<nlohmann::json> parseTmeetAuthStatus(std::string_view stdout_text) {
  bool saw_not_logged_in = false, saw_logged_in = false, refresh_expired = false;
  std::optional<std::string> user_name;

  forEachLine(stdout_text, [&](std::string_view line) {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    const std::string_view left = line.substr(i);
    if (left.starts_with("Not logged in.")) saw_not_logged_in = true;
    if (line == "Logged in") saw_logged_in = true;
    if (left.starts_with("RefreshToken:")) {
      std::string_view rest = left.substr(13);
      if (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
        while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
        if (rest.starts_with("expired") && (rest.size() == 7 || !isWordChar(rest[7]))) refresh_expired = true;
      }
    }
    if (!user_name.has_value() && left.starts_with("UserName:")) {
      std::string_view rest = left.substr(9);
      if (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
        rest = trimSpacesTabs(rest);
        if (!rest.empty()) user_name = std::string(rest);
      }
    }
  });

  if (saw_not_logged_in) return nlohmann::json{{"state", "signed-out"}};
  if (!saw_logged_in) return std::nullopt;
  if (refresh_expired) return nlohmann::json{{"state", "signed-out"}};
  nlohmann::json account = {{"state", "connected"}};
  if (user_name.has_value()) account["userName"] = *user_name;
  return account;
}

Result<std::string> tmeetCheck(CliOperationControl& control, std::stop_token stop) {
  auto res = runExpectZero(control, "auth-status", {"auth", "status"}, stop);
  if (!res) return res.error();
  auto parsed = parseTmeetAuthStatus(res->stdout_text);
  if (!parsed.has_value()) return Error::make(ErrorDomain::Format, "TMEET_STATUS_UNKNOWN", "tmeet: unknown status");
  const std::string st = (*parsed)["state"].get<std::string>();
  control.publish(std::move(*parsed));
  return st;
}

Result<void> tmeetPerform(std::string_view op_kind, CliOperationControl& control, std::stop_token stop) {
  if (op_kind == "check") {
    auto r = tmeetCheck(control, stop);
    return r ? Result<void>::success() : Result<void>(r.error());
  }
  if (op_kind == "sign-in") {
    control.stage("authorizing");
    CliRunCommandOptions opts;
    opts.awaits_user = true;
    opts.on_stdout_line = [&](std::string_view line) {
      if (auto url = matchTmeetAuthorizeUrlLine(line)) (void)control.offer(*url);
    };
    if (auto r = runExpectZero(control, "auth-login", {"auth", "login", "--no-browser"}, stop, opts); !r) return r.error();
    control.stage("checking");
    auto st = tmeetCheck(control, stop);
    if (!st) return st.error();
    if (*st != "connected") return Error::make(ErrorDomain::Io, "TMEET_LOGIN_UNVERIFIED", "tmeet: not connected");
    return Result<void>::success();
  }
  if (op_kind == "sign-out") {
    control.stage("signing-out");
    // 先检本地状态：已登出直返，避免 tmeet auth logout 无凭据时返回退出码 1
    auto pre = tmeetCheck(control, stop);
    if (!pre) return pre.error();
    if (*pre == "signed-out") return Result<void>::success();
    if (auto r = runExpectZero(control, "auth-logout", {"auth", "logout"}, stop); !r) return r.error();
    auto post = tmeetCheck(control, stop);
    return post ? Result<void>::success() : Result<void>(post.error());
  }
  return Error::make(ErrorDomain::Format, "TMEET_UNKNOWN_OP", "Unknown Tencent Meeting operation");
}

}  // namespace

// ---------------------------------------------------------------------------
// 4 个 CLI 连接器双语展示构建器
// ---------------------------------------------------------------------------

ConnectorAccountDisplay presentFeishuAccount(const CliAccountView& view) {
  if (view.operation.has_value()) {
    const auto& op = *view.operation;
    if (op.kind == "check") {
      return checkingDisplay(
          op.phase == "downloading" ? LocalizedText{"正在下载飞书 CLI", "Downloading the Feishu CLI"} : checkingConnLabel(),
          op.cancellable);
    }
    ConnectorAccountDisplay d;
    d.phase = ConnectorAccountPhase::Connecting;
    d.badge = LocalizedText{"连接中", "Connecting"};
    const bool is_sign_out = (op.kind == "sign-out" || op.phase == "signing-out");
    if (is_sign_out) d.status = {"正在退出登录", "Signing out"};
    else if (op.phase == "downloading") d.status = {"正在下载飞书 CLI", "Downloading the Feishu CLI"};
    else if (op.phase == "configuring") d.status = {"第 1 步：关联飞书应用", "Step 1: Link a Feishu app"};
    else if (op.phase == "authorizing") d.status = {"第 2 步：登录飞书账号", "Step 2: Sign in to Feishu"};
    else d.status = {"正在连接", "Connecting"};

    if (!op.authorization_url.empty()) {
      d.buttons.push_back(openBtn({"打开飞书页面", "Open Feishu page"}, op.authorization_url));
      if (!is_sign_out && op.phase == "configuring") {
        d.detail = LocalizedText{
            "在打开的飞书页面中新建或选择应用，完成后回到这里登录。页面没有打开时，点击“打开飞书页面”。",
            "Create or choose an app on the Feishu page, then come back here to sign in. If the page did not open, select Open Feishu page."};
      } else if (!is_sign_out && op.phase == "authorizing") {
        d.detail = LocalizedText{
            "在打开的飞书页面中确认授权，完成后回到这里查看结果。页面没有打开时，点击“打开飞书页面”。",
            "Confirm the authorization on the Feishu page, then come back here to see the result. If the page did not open, select Open Feishu page."};
      }
    }
    if (op.cancellable) d.buttons.push_back(cancelBtn());
    return d;
  }

  auto failure = failureFromResult(
      view, "link-app",
      {"飞书应用关联未完成。若飞书页面已显示成功，请检查 DSH 对本机配置与系统凭据的访问权限，再次关联时请选择已有应用",
       "Feishu app linking did not finish. If the Feishu page reported success, check DSH access to local configuration and system credentials, then choose the existing app when linking again."});
  const LocalizedText unavail_dt{"已保留现有配置和登录，可以稍后重试。", "The existing setup and sign-in are kept. Try again later."};
  const std::string_view state = accountStateOf(view);
  const std::string app_id = optionalStringField(view.account, "appId").value_or("");

  if (state == "unchecked") {
    return failure.has_value() ? unavailableDisplay(unavailConnLabel(), unavail_dt, {}, std::move(failure))
                               : checkingDisplay(checkingConnLabel(), false);
  }
  if (state == "not-installed") {
    return unavailableDisplay(unavailConnLabel(),
                              {"没能下载飞书 CLI，请检查网络或代理后重试。",
                               "The Feishu CLI could not be downloaded. Check the network or proxy, then retry."},
                              {}, std::move(failure));
  }
  if (state == "unconfigured") {
    return disconnectedDisplay(
        disconnectedLabel(), disconnectedLabel(), {"关联飞书应用", "Link Feishu app"}, "link-app",
        {"先关联一个飞书应用（可以新建，也可以选择已有应用），再登录飞书账号。连接后，可以在对话中使用飞书文档、消息及其他你授权的功能。",
         "Link a Feishu app first, either a new one or one you already have, then sign in to Feishu. After that, you can use Feishu docs, messages, and other features you authorize in conversations."},
        {}, std::move(failure));
  }
  if (state == "signed-out") {
    return disconnectedDisplay(
        disconnectedLabel(), disconnectedLabel(), {"登录飞书账号", "Sign in to Feishu"}, "sign-in",
        {"已关联飞书应用。登录飞书账号后，就可以在对话中使用飞书。",
         "A Feishu app is linked. Sign in to Feishu to use it in conversations."},
        feishuAppNotes(app_id), std::move(failure));
  }
  if (state == "unverified") {
    return unavailableDisplay(unavailConnLabel(), unavail_dt, feishuAppNotes(app_id), std::move(failure));
  }

  const auto user = optionalStringField(view.account, "userName");
  LocalizedText detail = user.has_value()
                             ? LocalizedText{"已登录为 {name}。可以在对话中直接请 Agent 使用飞书。",
                                             "Signed in as {name}. Ask the agent to use Feishu directly in a conversation.",
                                             {{"name", *user}}}
                             : LocalizedText{"可以在对话中直接请 Agent 使用飞书。",
                                             "Ask the agent to use Feishu directly in a conversation."};
  return {ConnectorAccountPhase::Connected, connectedLabel(), connectedLabel(),
          {startBtn({"退出登录", "Sign out"}, "sign-out", ConnectorButtonVariant::Outline,
                    ConnectorAccountConfirm{
                        {"退出飞书登录？", "Sign out of Feishu?"},
                        {"将退出飞书 CLI 的默认账号，这台电脑终端里的 lark-cli 也会一起退出。已关联的飞书应用会保留。",
                         "This signs out the Feishu CLI's default account, including lark-cli in this computer's terminal. The linked Feishu app is kept."},
                        {"退出登录", "Sign out"}})},
          {}, std::move(detail), feishuAppNotes(app_id), std::move(failure)};
}

ConnectorAccountDisplay presentWecomAccount(const CliAccountView& view) {
  if (view.operation.has_value()) {
    const auto& op = *view.operation;
    if (op.kind == "check") {
      return checkingDisplay(
          op.phase == "downloading" ? LocalizedText{"正在下载企业微信技能", "Downloading the WeCom skills"}
                                    : LocalizedText{"正在检查授权", "Checking authorization"},
          op.cancellable);
    }
    ConnectorAccountDisplay d;
    d.phase = ConnectorAccountPhase::Connecting;
    d.status = (op.phase == "authorizing") ? LocalizedText{"等待扫码授权", "Waiting for the QR code scan"}
                                           : LocalizedText{"正在确认授权", "Confirming authorization"};
    d.badge = LocalizedText{"授权中", "Authorizing"};
    if (!op.authorization_url.empty()) {
      d.buttons.push_back(openBtn({"打开扫码页面", "Open QR code page"}, op.authorization_url));
      d.detail = LocalizedText{
          "在打开的页面中用企业微信扫码并确认，完成后回到这里查看结果。页面没有打开时，点击“打开扫码页面”。",
          "Scan the QR code with WeCom on the page that opened and confirm, then come back here to see the result. If the page did not open, select Open QR code page."};
    }
    if (op.cancellable) d.buttons.push_back(cancelBtn());
    return d;
  }

  auto failure = failureFromResult(view);
  const LocalizedText unavail_st{"暂时无法读取授权状态", "Cannot read authorization right now"};
  const std::string_view state = accountStateOf(view);
  if (state == "unchecked") {
    return failure.has_value()
               ? unavailableDisplay(unavail_st,
                                    {"没能读取 wecom-cli 的授权状态，可以稍后重试。", "The wecom-cli authorization could not be read. Try again later."},
                                    {}, std::move(failure))
               : checkingDisplay({"正在检查授权", "Checking authorization"}, false);
  }
  if (state == "not-installed") {
    return unavailableDisplay(unavail_st,
                              {"没能下载企业微信技能，请确认这台电脑能访问 GitHub，然后重试。",
                               "The WeCom skills could not be downloaded. Check that this computer can reach GitHub, then retry."},
                              {}, std::move(failure));
  }
  if (state == "unauthorized") {
    return disconnectedDisplay(
        {"未授权", "Not authorized"}, {"未授权", "Not authorized"}, {"连接企业微信", "Connect WeCom"}, "connect",
        {"用企业微信扫码绑定一个智能机器人。授权后，可以在对话中通过这个机器人使用企业微信的文档、日程、会议、待办和消息等功能。",
         "Scan a QR code with WeCom to bind a smart bot. After that, you can use WeCom docs, calendar, meetings, to-dos, messages, and other features through this bot in conversations."},
        {}, std::move(failure));
  }

  std::vector<ConnectorAccountNote> notes;
  if (auto bot_id = optionalStringField(view.account, "botId")) {
    notes.push_back({{"已绑定机器人：{id}", "Bound bot: {id}", {{"id", *bot_id}}}, std::nullopt});
  }
  return {ConnectorAccountPhase::Connected, {"已授权", "Authorized"}, LocalizedText{"已授权", "Authorized"},
          {startBtn({"更换机器人", "Change bot"}, "connect", ConnectorButtonVariant::Outline,
                    ConnectorAccountConfirm{
                        {"更换机器人？", "Change the bot?"},
                        {"将重新扫码绑定一个智能机器人，替换这台电脑上 wecom-cli 当前绑定的机器人，终端里的 wecom-cli 也一起更换。",
                         "You will scan a QR code to bind another smart bot. It replaces the bot that wecom-cli on this computer is bound to, including the wecom-cli in your terminal."},
                        {"更换机器人", "Change bot"}})},
          {}, LocalizedText{"可以在对话中直接请 Agent 使用企业微信。", "Ask the agent to use WeCom directly in a conversation."},
          std::move(notes), std::move(failure)};
}

ConnectorAccountDisplay presentDingtalkAccount(const CliAccountView& view) {
  static const SignInOutPresenterCopy kCopy{
      {"正在下载 dws 及其技能", "Downloading dws and its skills"},
      {"等待在钉钉页面授权", "Waiting for authorization on the DingTalk page"},
      {"打开授权页面", "Open authorization page"},
      {"在打开的钉钉页面中扫码确认，完成后回到这里查看结果。页面没有打开时，点击“打开授权页面”。",
       "Scan and confirm on the DingTalk page that opened, then come back here to see the result. If the page did not open, select Open authorization page."},
      {"没能下载 dws 或它的技能，请检查网络或代理后重试。",
       "dws or its skills could not be downloaded. Check the network or proxy, then retry."},
      {"登录已加入组织的钉钉账号后，就可以在对话中使用日程、待办、文档、AI 表格、群聊和通讯录等功能。组织管理员需要先在钉钉开发者后台开启 CLI 访问；未开启时，可以在授权页向管理员申请。",
       "Sign in with a DingTalk account that belongs to an organization to use calendar, to-dos, docs, AI tables, group chats, contacts, and more in conversations. An organization admin must first turn on CLI access in the DingTalk developer console; until then, you can request it on the authorization page."},
      {"连接钉钉", "Connect DingTalk"},
      {"退出钉钉登录？", "Sign out of DingTalk?"},
      {"将退出当前钉钉账号，这台电脑终端里的 dws 也会退出这个账号；本机登录的其他组织账号不受影响。",
       "This signs out the current DingTalk account, including in dws in this computer's terminal. Accounts of other organizations signed in on this computer stay signed in."},
      "sign-in",
      {"登录未完成，请重试。如果组织还没有开启 CLI 访问，请联系组织管理员开启，或在授权页申请。",
       "Sign-in did not finish. Try again. If your organization has not turned on CLI access, ask an organization admin to turn it on, or request it on the authorization page."},
      true,
      true,
  };
  const auto user = optionalStringField(view.account, "userName");
  const auto corp = optionalStringField(view.account, "corpName");
  LocalizedText detail =
      !user.has_value()
          ? LocalizedText{"可以在对话中直接请 Agent 使用钉钉。", "Ask the agent to use DingTalk directly in a conversation."}
          : (!corp.has_value()
                 ? LocalizedText{"已登录为 {name}。可以在对话中直接请 Agent 使用钉钉。",
                                 "Signed in as {name}. Ask the agent to use DingTalk directly in a conversation.",
                                 {{"name", *user}}}
                 : LocalizedText{"已登录为 {org} 的 {name}。可以在对话中直接请 Agent 使用钉钉。",
                                 "Signed in as {name} at {org}. Ask the agent to use DingTalk directly in a conversation.",
                                 {{"name", *user}, {"org", *corp}}});
  return presentSignInOutCli(view, kCopy, std::move(detail));
}

ConnectorAccountDisplay presentTencentMeetingAccount(const CliAccountView& view) {
  static const SignInOutPresenterCopy kCopy{
      {"正在下载腾讯会议技能", "Downloading the Tencent Meeting skill"},
      {"等待在腾讯会议页面授权", "Waiting for authorization on the Tencent Meeting page"},
      {"打开腾讯会议页面", "Open Tencent Meeting page"},
      {"在打开的腾讯会议页面中确认授权，完成后回到这里查看结果。页面没有打开时，点击“打开腾讯会议页面”。",
       "Confirm the authorization on the Tencent Meeting page that opened, then come back here to see the result. If the page did not open, select Open Tencent Meeting page."},
      {"没能下载腾讯会议技能，请确认这台电脑能访问 GitHub，然后重试。",
       "The Tencent Meeting skill could not be downloaded. Check that this computer can reach GitHub, then retry."},
      {"登录腾讯会议账号后，就可以在对话中使用会议、录制、纪要和会议报告等功能。",
       "Sign in to Tencent Meeting to use meetings, recordings, minutes, meeting reports, and other features in conversations."},
      {"连接腾讯会议", "Connect Tencent Meeting"},
      {"退出腾讯会议登录？", "Sign out of Tencent Meeting?"},
      {"将退出 tmeet 的登录，这台电脑终端里的 tmeet 也会一起退出。",
       "This signs out tmeet, including tmeet in this computer's terminal."},
      {}, {}, false, false,
  };
  const auto user = optionalStringField(view.account, "userName");
  LocalizedText detail =
      user.has_value()
          ? LocalizedText{"已登录为 {name}。可以在对话中直接请 Agent 使用腾讯会议。",
                          "Signed in as {name}. Ask the agent to use Tencent Meeting directly in a conversation.",
                          {{"name", *user}}}
          : LocalizedText{"可以在对话中直接请 Agent 使用腾讯会议。",
                          "Ask the agent to use Tencent Meeting directly in a conversation."};
  return presentSignInOutCli(view, kCopy, std::move(detail));
}

// ---------------------------------------------------------------------------
// 账号规格与 CliAccountRegistration 组装工厂
// ---------------------------------------------------------------------------

CliConnectorAccountSpec makeFeishuAccountSpec() {
  return {{{"check", std::nullopt},
           {"link-app", LocalizedText{"飞书应用已关联，下一步登录飞书账号", "Feishu app linked. Next, sign in to Feishu."}},
           {"sign-in", LocalizedText{"飞书已连接", "Feishu connected"}},
           {"sign-out", LocalizedText{"已退出飞书登录", "Signed out of Feishu"}}},
          {"downloading", "configuring", "authorizing"},
          nlohmann::json{{"state", "unchecked"}},
          {{"飞书账号", "Feishu account"},
           {"飞书账号与这台电脑终端里的飞书 CLI 共用。",
            "The Feishu account is shared with the Feishu CLI in this computer's terminal."},
           {{"连接飞书账号", "Connect your Feishu account"},
            {"飞书插件已开启。连接你的飞书账号后，就可以在对话中使用它。",
             "The Feishu plugin is on. Connect your Feishu account to use it in conversations."},
            {"连接飞书", "Connect Feishu"}}},
          feishuPerform,
          presentFeishuAccount};
}

CliConnectorAccountSpec makeWecomAccountSpec() {
  return {{{"check", std::nullopt}, {"connect", LocalizedText{"企业微信已授权", "WeCom authorized"}}},
          {"downloading", "authorizing"},
          nlohmann::json{{"state", "unchecked"}},
          {{"企业微信授权", "WeCom authorization"},
           {"授权与这台电脑终端里的 wecom-cli 共用；关闭插件不会解除授权。",
            "The authorization is shared with wecom-cli in this computer's terminal. Turning the plugin off does not revoke it."},
           {{"连接企业微信", "Connect WeCom"},
            {"企业微信插件已开启。扫码授权后，就可以在对话中使用它。",
             "The WeCom plugin is on. Scan a QR code to authorize it, then use it in conversations."},
            {"连接企业微信", "Connect WeCom"}}},
          wecomPerform,
          presentWecomAccount};
}

CliConnectorAccountSpec makeDingtalkAccountSpec() {
  auto session = std::make_shared<DingtalkSessionState>();
  return {{{"check", std::nullopt},
           {"sign-in", LocalizedText{"钉钉已连接", "DingTalk connected"}},
           {"sign-out", LocalizedText{"已退出钉钉登录", "Signed out of DingTalk"}}},
          {"downloading", "authorizing"},
          nlohmann::json{{"state", "unchecked"}},
          {{"钉钉账号", "DingTalk account"},
           {"钉钉账号与这台电脑终端里的 dws 共用；关闭插件不会退出登录。",
            "The DingTalk account is shared with dws in this computer's terminal. Turning the plugin off does not sign out."},
           {{"连接钉钉账号", "Connect your DingTalk account"},
            {"钉钉插件已开启。连接你的钉钉账号后，就可以在对话中使用它。",
             "The DingTalk plugin is on. Connect your DingTalk account to use it in conversations."},
            {"连接钉钉", "Connect DingTalk"}}},
          [session](std::string_view op, CliOperationControl& ctl, std::stop_token stop) {
            return dingtalkPerform(session, op, ctl, stop);
          },
          presentDingtalkAccount};
}

CliConnectorAccountSpec makeTencentMeetingAccountSpec() {
  return {{{"check", std::nullopt},
           {"sign-in", LocalizedText{"腾讯会议已连接", "Tencent Meeting connected"}},
           {"sign-out", LocalizedText{"已退出腾讯会议登录", "Signed out of Tencent Meeting"}}},
          {"downloading", "authorizing"},
          nlohmann::json{{"state", "unchecked"}},
          {{"腾讯会议账号", "Tencent Meeting account"},
           {"腾讯会议账号与这台电脑终端里的 tmeet 共用；关闭插件不会退出登录。",
            "The Tencent Meeting account is shared with tmeet in this computer's terminal. Turning the plugin off does not sign it out."},
           {{"连接腾讯会议账号", "Connect your Tencent Meeting account"},
            {"腾讯会议插件已开启。连接你的腾讯会议账号后，就可以在对话中使用它。",
             "The Tencent Meeting plugin is on. Connect your Tencent Meeting account to use it in conversations."},
            {"连接腾讯会议", "Connect Tencent Meeting"}}},
          tmeetPerform,
          presentTencentMeetingAccount};
}

Result<CliAccountRegistration> buildOfficialCliAccountRegistration(
    std::string_view connector_id,
    std::function<std::filesystem::path()> executable_fn,
    std::optional<CliAccountPreparation> prepare,
    std::function<void()> on_before_perform) {
  const auto* catalog = findOfficialConnectorById(connector_id);
  if (catalog == nullptr || catalog->kind != OfficialConnectorKind::Cli) {
    return Error::make(ErrorDomain::Format, "UNKNOWN_CLI_CONNECTOR",
                       "Unknown official CLI connector: " + std::string(connector_id));
  }

  CliConnectorAccountSpec acc;
  if (connector_id == "feishu") acc = makeFeishuAccountSpec();
  else if (connector_id == "wecom") acc = makeWecomAccountSpec();
  else if (connector_id == "dingtalk") acc = makeDingtalkAccountSpec();
  else if (connector_id == "tencent-meeting") acc = makeTencentMeetingAccountSpec();
  else return Error::make(ErrorDomain::Format, "UNKNOWN_CLI_CONNECTOR", "Unsupported CLI connector");

  CliAccountRegistration reg;
  reg.name = catalog->id;
  reg.plugin_id = catalog->id;
  reg.package_name = catalog->package_name;
  reg.product = catalog->cli_product;
  reg.program = catalog->cli_program;
  reg.executable_fn = std::move(executable_fn);
  reg.scripts = catalog->scripts_use_path;
  reg.authorization_hosts = catalog->authorization_hosts;
  reg.operations = std::move(acc.operations);
  reg.check_operation = "check";
  reg.cancellable_phases = std::move(acc.cancellable_phases);
  reg.initial_account = std::move(acc.initial_account);
  reg.prepare = std::move(prepare);
  reg.copy = std::move(acc.copy);
  reg.present = std::move(acc.present);
  reg.perform = on_before_perform
                    ? [hook = std::move(on_before_perform), inner = std::move(acc.perform)](
                          std::string_view op, CliOperationControl& ctl, std::stop_token stop) {
                        hook();
                        return inner(op, ctl, stop);
                      }
                    : std::move(acc.perform);
  return reg;
}

}  // namespace dsh::plugin
