// AppController 统一斜杠命令派发、二级选择浮层、视觉能力预检与后台会话投递
#include "ui/state/app_controller.h"

#include "agent/agent_loop.h"
#include "agent/goal_state.h"
#include "agent/multi/session_turn_pump.h"
#include "agent/session_manager.h"
#include "agent/surface.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/session_store.h"
#include "plugin/services/mcp_manager_service.h"
#include "ui/views/inspect/timeline_views.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dsh::ui {

namespace {

std::string trimAscii(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  size_t e = s.size();
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
  return std::string(s.substr(b, e - b));
}

std::string toLowerAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

// 解析客户端动作及 Host 注册表命令名（优先查 SlashCommandRegistry 主名/别名，再匹配纯客户端动作）
std::string resolveSlashCommandCanonical(const agent::SlashCommandRegistry* reg, std::string_view raw_token) {
  std::string tok = trimAscii(raw_token);
  if (!tok.empty() && tok.front() == '/') tok.erase(tok.begin());
  if (tok.empty()) return {};
  if (reg) {
    if (auto sp = reg->findByNameOrAlias(tok)) return sp->name;
  }
  const std::string low = toLowerAscii(tok);
  if (low == "file" || tok == "文件") return "file";
  if (low == "model" || tok == "模型") return "model";
  if (low == "side" || tok == "侧边对话" || tok == "侧栏对话") return "side";
  if (low == "timeline") return "timeline";
  return low;
}

std::optional<std::string> parsePermissionPresetArg(std::string_view raw) {
  const std::string low = toLowerAscii(raw);
  if (low == "read-only" || low == "readonly" || low == "ro") return "read-only";
  if (low == "workspace-write" || low == "workspace" || low == "ww") return "workspace-write";
  if (low == "auto" || low == "auto-review") return "auto";
  if (low == "danger-full-access" || low == "full-access" || low == "full" || low == "danger") {
    return "danger-full-access";
  }
  return std::nullopt;
}

bool isPlanOffArg(std::string_view raw) {
  const std::string low = toLowerAscii(raw);
  return low == "off" || low == "exit" || low == "stop" || raw == "关" || raw == "关闭" || raw == "退出";
}

// 后台会话轮次驱动 RAII 守卫：确保 unpinSession、后台状态广播与索引/尾窗缓存失效在任意退出路径均执行
struct BgTurnDriveGuard {
  std::function<void()> on_finish;

  explicit BgTurnDriveGuard(std::function<void()> finish_fn) : on_finish(std::move(finish_fn)) {}
  BgTurnDriveGuard(const BgTurnDriveGuard&) = delete;
  BgTurnDriveGuard& operator=(const BgTurnDriveGuard&) = delete;
  BgTurnDriveGuard(BgTurnDriveGuard&& other) noexcept : on_finish(std::move(other.on_finish)) {
    other.on_finish = nullptr;
  }
  ~BgTurnDriveGuard() {
    if (on_finish) on_finish();
  }
};

}  // namespace

std::vector<compat::SessionEvent> AppController::makeCommandAuditEvents(compat::SessionSeq start_seq,
                                                                        int64_t ts_ms,
                                                                        const std::string& cmd_id,
                                                                        const std::string& name,
                                                                        const std::string& args,
                                                                        const std::string& raw_input,
                                                                        bool ok,
                                                                        const std::string& result_text) {
  const std::string id = cmd_id.empty() ? ("cmd-" + crypto::randomUuidV4().substr(0, 8)) : cmd_id;
  const std::string input = raw_input.empty() ? ("/" + name + (args.empty() ? "" : (" " + args))) : raw_input;
  const compat::SessionSeq done_seq = (start_seq == 0) ? 0 : (start_seq + 1);
  return {
      compat::SessionEvent{"command/run", start_seq, ts_ms, {
          {"commandId", id},
          {"name", name},
          {"args", args},
          {"input", input},
      }},
      compat::SessionEvent{"command/done", done_seq, ts_ms, {
          {"commandId", id},
          {"kind", ok ? "ok" : "error"},
          {"text", result_text},
      }},
  };
}

void AppController::recordCommandAuditAsync(std::string session_id,
                                            std::filesystem::path log_path,
                                            std::string cmd_id,
                                            std::string name,
                                            std::string args,
                                            std::string raw_input,
                                            bool ok,
                                            std::string result_text) {
  if (session_id.empty()) return;
  const std::string id = cmd_id.empty() ? ("cmd-" + crypto::randomUuidV4().substr(0, 8)) : std::move(cmd_id);
  mutateSessionOnStrand(
      std::move(session_id), std::move(log_path),
      [id, name, args, raw_input, ok, result_text](const std::shared_ptr<agent::AgentLoop>& live) {
        auto evs = makeCommandAuditEvents(0, nowEpochMs(), id, name, args, raw_input, ok, result_text);
        auto r1 = live->appendDomainEvent("command/run", std::move(evs[0].data));
        auto r2 = live->appendDomainEvent("command/done", std::move(evs[1].data));
        return static_cast<bool>(r1) && static_cast<bool>(r2);
      },
      [id, name, args, raw_input, ok, result_text](const compat::SessionHeader&, compat::SessionSeq next_seq) {
        return makeCommandAuditEvents(next_seq, nowEpochMs(), id, name, args, raw_input, ok, result_text);
      });
}

bool AppController::checkVisionImagesForSession(std::string_view session_id,
                                                const std::vector<std::wstring>& attachments) {
  const bool has_img = std::any_of(attachments.begin(), attachments.end(),
                                   [](const std::wstring& p) { return isSupportedVisionImagePath(p); });
  if (!has_img) return true;
  const llm::ModelSelection sel = modelSelectionForSession(session_id);
  if (!agent::modelSupportsImages(providers_, sel)) {
    showSidebarToast(
        std::wstring(tr(L"当前模型不支持图片输入，请切换支持视觉的模型或移除图片后再发送",
                        L"Current model does not support images; switch to a vision model or remove images")),
        ToastTone::Warning);
    return false;
  }
  return true;
}

void AppController::clearSessionDraftOnly(const std::string& sid) {
  if (sid == active_session_id_) {
    composer_draft_.clear();
    saveCurrentSessionDraft();
    notifyUiChanged();
    return;
  }
  setSessionDraft(sid, L"");
}

void AppController::consumeSessionDraftAndAttachments(const std::string& sid) {
  if (sid == active_session_id_) {
    composer_draft_.clear();
    pending_attachments_.clear();
    saveCurrentSessionDraft();
    notifyUiChanged();
    return;
  }
  if (auto it = session_drafts_.find(sid); it != session_drafts_.end()) {
    it->second.draft.clear();
    it->second.attachments.clear();
    if (!it->second.quote_chip.has_value()) {
      session_drafts_.erase(it);
    }
    persistUiPrefsJsonAsync();
    notifyUiChanged();
  }
}

void AppController::openComposerCommandPopup(ComposerCommandPopup kind,
                                             size_t consume_start,
                                             size_t consume_end,
                                             std::string target_session_id,
                                             bool is_main_composer) {
  composer_cmd_popup_ = kind;
  composer_cmd_popup_is_main_ = is_main_composer;
  composer_cmd_popup_target_sid_ =
      (is_main_composer && target_session_id.empty()) ? active_session_id_ : std::move(target_session_id);
  composer_popup_tok_start_ = consume_start;
  composer_popup_tok_end_ = consume_end;
  composer_popup_tok_snapshot_ =
      is_main_composer ? composer_draft_ : sessionDraft(composer_cmd_popup_target_sid_);
  notifyUiChanged();
}

void AppController::closeComposerCommandPopup(bool consume_token) {
  if (composer_cmd_popup_ == ComposerCommandPopup::None) return;
  if (consume_token) {
    if (composer_cmd_popup_is_main_) {
      if (composer_draft_ == composer_popup_tok_snapshot_) {
        if (composer_popup_tok_start_ != std::wstring::npos &&
            composer_popup_tok_start_ <= composer_popup_tok_end_ &&
            composer_popup_tok_end_ <= composer_draft_.size()) {
          (void)consumeComposerRange(composer_popup_tok_start_, composer_popup_tok_end_);
        } else {
          composer_draft_.clear();
          saveCurrentSessionDraft();
        }
      }
    } else if (!composer_cmd_popup_target_sid_.empty()) {
      const std::wstring cur = sessionDraft(composer_cmd_popup_target_sid_);
      if (cur == composer_popup_tok_snapshot_) {
        if (composer_popup_tok_start_ != std::wstring::npos &&
            composer_popup_tok_start_ <= composer_popup_tok_end_ &&
            composer_popup_tok_end_ <= cur.size()) {
          (void)consumeSessionDraftRange(composer_cmd_popup_target_sid_,
                                         composer_popup_tok_start_, composer_popup_tok_end_);
        } else {
          setSessionDraft(composer_cmd_popup_target_sid_, L"");
        }
      }
    }
  }
  composer_cmd_popup_ = ComposerCommandPopup::None;
  composer_cmd_popup_target_sid_.clear();
  composer_cmd_popup_is_main_ = true;
  composer_popup_tok_start_ = std::wstring::npos;
  composer_popup_tok_end_ = 0;
  composer_popup_tok_snapshot_.clear();
  notifyUiChanged();
}

bool AppController::consumeComposerRange(size_t start, size_t end) {
  if (start == std::wstring::npos || start > end || end > composer_draft_.size()) return false;
  std::wstring next = composer_draft_.substr(0, start) + composer_draft_.substr(end);
  if (start == 0) {
    while (!next.empty() && (next.front() == L' ' || next.front() == L'\t')) next.erase(next.begin());
  }
  composer_draft_ = std::move(next);
  saveCurrentSessionDraft();
  notifyUiChanged();
  return true;
}

bool AppController::tryExecuteBareSlashCommand(std::wstring_view cmd_name) {
  return tryExecuteBareSlashCommandForSession(active_session_id_, cmd_name, /*is_main_composer=*/true);
}

bool AppController::tryExecuteBareSlashCommandForSession(std::string_view session_id,
                                                         std::wstring_view cmd_name,
                                                         bool is_main_composer) {
  const std::string sid(session_id);
  const std::string name = resolveSlashCommandCanonical(slash_commands_.get(), utf::wideToUtf8(cmd_name));
  if (name == "compact") {
    compactSessionById(sid);
    return true;
  }
  if (name == "plan") {
    const bool cur_plan = isPlanModeForSession(sid);
    if (!cur_plan && !isPlanModeAllowedForSession(sid)) {
      showSidebarToast(std::wstring(tr(L"当前预设模式未启用 Plan 模式", L"Plan mode is disabled in this preset")),
                       ToastTone::Warning);
      return true;
    }
    const bool next = !cur_plan;
    setPlanModeForSession(sid, next, /*record_audit=*/true, "/plan");
    showSidebarToast(next ? std::wstring(tr(L"已进入 Plan 模式", L"Entered Plan mode"))
                          : std::wstring(tr(L"已退出 Plan 模式", L"Exited Plan mode")),
                     ToastTone::Neutral);
    return true;
  }
  if (name == "model") {
    openComposerCommandPopup(ComposerCommandPopup::Model, std::wstring::npos, 0, sid, is_main_composer);
    return true;
  }
  if (name == "permission") {
    openComposerCommandPopup(ComposerCommandPopup::Permission, std::wstring::npos, 0, sid, is_main_composer);
    return true;
  }
  if (name == "export") {
    exportSessionLogById(sid, (sid == active_session_id_) ? active_log_path_ : std::filesystem::path{});
    return true;
  }
  if (name == "feedback") {
    openFeedbackDialog(0u, 0, sid);
    return true;
  }
  if (name == "file") {
    pickAndAddAttachmentsForSession(sid);
    return true;
  }
  if (name == "goal") {
    if (sid == active_session_id_) {
      handleGoalSlashCommand({});
    } else {
      showSidebarToast(std::wstring(tr(L"用法：/goal <目标描述> | /goal pause | resume | clear",
                                       L"Usage: /goal <objective> | /goal pause | resume | clear")),
                       ToastTone::Neutral);
    }
    return true;
  }
  if (is_main_composer && name == "side") {
    if (!isSidechatEnabled()) return false;
    forkSideSession({});
    return true;
  }
  if (is_main_composer && name == "timeline") {
    resetTimelineSessionToActiveRoot(active_session_id_);
    openPluginDockTab(L"timeline", std::wstring(tr(L"时间线", L"Timeline")));
    return true;
  }
  return false;
}

AppController::SlashDispatchStatus AppController::dispatchSlashCommandForSession(
    const std::string& target_sid,
    bool is_main_composer,
    bool use_complementary,
    std::string& in_out_trimmed,
    std::vector<std::wstring>& in_out_attachments,
    std::function<void(bool)> on_done) {
  if (in_out_trimmed.empty() || in_out_trimmed.front() != '/') {
    return SlashDispatchStatus::NotSlashOrPassThrough;
  }

  const size_t ws_pos = in_out_trimmed.find_first_of(" \t\r\n");
  const bool is_bare = (ws_pos == std::string::npos);
  const std::string token_u8 = is_bare ? in_out_trimmed : in_out_trimmed.substr(0, ws_pos);
  const std::string bare_token = token_u8.size() > 1 ? token_u8.substr(1) : std::string{};
  std::string args = is_bare ? std::string{} : trimAscii(std::string_view(in_out_trimmed).substr(ws_pos + 1));

  const std::optional<agent::SlashCommandSpec> reg_spec =
      slash_commands_ ? slash_commands_->findByNameOrAlias(bare_token) : std::nullopt;
  const std::string canonical = resolveSlashCommandCanonical(slash_commands_.get(), token_u8);
  const bool is_mcp_cmd = in_out_trimmed.starts_with("/mcp:");
  const bool is_client_cmd =
      (canonical == "file" || canonical == "model" ||
       (is_main_composer && (canonical == "timeline" || (canonical == "side" && isSidechatEnabled()))));

  // 二维附件提交规则：有附件回车时仅放行 file 与 accept_attachments_on_submit==true 的指令，其余提示并保留草稿
  if (!in_out_attachments.empty() && (reg_spec.has_value() || is_client_cmd || is_mcp_cmd)) {
    const bool allow_atts =
        (canonical == "file") || (reg_spec.has_value() && reg_spec->accept_attachments_on_submit);
    if (!allow_atts) {
      showSidebarToast(std::wstring(tr(L"带附件时无法执行该斜杠指令，请先移除附件",
                                       L"Remove attachments before running this slash command")),
                       ToastTone::Warning);
      if (on_done) on_done(false);
      return SlashDispatchStatus::Rejected;
    }
  }

  std::filesystem::path target_log;
  std::string target_cwd = utf::wideToUtf8(active_workspace_w_);
  std::string target_preset = active_session_preset_id_;
  if (target_sid == active_session_id_) {
    target_log = active_log_path_;
  } else {
    for (const auto& r : sessions_) {
      if (r.id == target_sid) {
        target_log = r.log_path;
        if (!r.cwd.empty()) target_cwd = r.cwd;
        if (!r.agent_preset.empty()) target_preset = r.agent_preset;
        break;
      }
    }
  }

  if (canonical == "file") {
    clearSessionDraftOnly(target_sid);
    pickAndAddAttachmentsForSession(target_sid);
    if (on_done) on_done(true);
    return SlashDispatchStatus::Handled;
  }

  if (is_bare && (canonical == "model" || canonical == "permission")) {
    // 弹出面向 target_sid 的二级搜索选择器，保留草稿直至确认选择（Esc 取消恢复原输入）
    openComposerCommandPopup(
        canonical == "model" ? ComposerCommandPopup::Model : ComposerCommandPopup::Permission,
        std::wstring::npos, 0, target_sid, is_main_composer);
    if (on_done) on_done(true);
    return SlashDispatchStatus::Handled;
  }

  if (canonical == "permission") {
    auto preset = parsePermissionPresetArg(args);
    if (!preset.has_value()) {
      showSidebarToast(
          std::wstring(tr(L"无效权限预设，可选：read-only | workspace-write | auto | danger-full-access",
                          L"Invalid permission preset. Use: read-only | workspace-write | auto | danger-full-access")),
          ToastTone::Warning);
      if (on_done) on_done(false);
      return SlashDispatchStatus::Rejected;
    }
    if (*preset == "auto" && !isPluginActive("auto-review")) {
      showSidebarToast(std::wstring(tr(L"请先在插件中心启用「自动权限模式」插件",
                                       L"Enable the Auto permission mode plugin in Plugins before selecting 'auto'")),
                       ToastTone::Warning);
      if (on_done) on_done(false);
      return SlashDispatchStatus::Rejected;
    }
    clearSessionDraftOnly(target_sid);
    setSandboxModeForSession(target_sid, *preset, /*record_audit=*/true, in_out_trimmed);
    showSidebarToast(std::wstring(tr(L"权限预设已切换为：", L"Permission switched to: ")) + utf::utf8ToWide(*preset),
                     ToastTone::Success);
    if (on_done) on_done(true);
    return SlashDispatchStatus::Handled;
  }

  if (canonical == "plan") {
    if (is_bare || isPlanOffArg(args)) {
      const bool next_plan = is_bare ? !isPlanModeForSession(target_sid) : false;
      if (next_plan && !isPlanModeAllowedForSession(target_sid)) {
        showSidebarToast(std::wstring(tr(L"当前预设模式未启用 Plan 模式", L"Plan mode is disabled in this preset")),
                         ToastTone::Warning);
        if (on_done) on_done(false);
        return SlashDispatchStatus::Rejected;
      }
      clearSessionDraftOnly(target_sid);
      setPlanModeForSession(target_sid, next_plan, /*record_audit=*/true, in_out_trimmed);
      showSidebarToast(next_plan ? std::wstring(tr(L"已进入 Plan 模式", L"Entered Plan mode"))
                                 : std::wstring(tr(L"已退出 Plan 模式", L"Exited Plan mode")),
                       ToastTone::Neutral);
      if (on_done) on_done(true);
      return SlashDispatchStatus::Handled;
    }
    // /plan <msg> 先校验目标会话预设权限与视觉能力，全部通过后再切入 Plan 模式并继续投递正文
    if (!isPlanModeAllowedForSession(target_sid)) {
      showSidebarToast(std::wstring(tr(L"当前预设模式未启用 Plan 模式", L"Plan mode is disabled in this preset")),
                       ToastTone::Warning);
      if (on_done) on_done(false);
      return SlashDispatchStatus::Rejected;
    }
    if (!checkVisionImagesForSession(target_sid, in_out_attachments)) {
      if (on_done) on_done(false);
      return SlashDispatchStatus::Rejected;
    }
    setPlanModeForSession(target_sid, true, /*record_audit=*/true, in_out_trimmed);
    in_out_trimmed = std::move(args);
    return SlashDispatchStatus::NotSlashOrPassThrough;
  }

  if (canonical == "compact") {
    clearSessionDraftOnly(target_sid);
    compactSessionById(target_sid, std::move(args));
    if (on_done) on_done(true);
    return SlashDispatchStatus::Handled;
  }

  if (canonical == "export") {
    clearSessionDraftOnly(target_sid);
    exportSessionLogById(target_sid, target_log);
    if (on_done) on_done(true);
    return SlashDispatchStatus::Handled;
  }

  if (canonical == "feedback") {
    if (is_bare || args.empty()) {
      clearSessionDraftOnly(target_sid);
      openFeedbackDialog(0u, 0, target_sid);
      if (on_done) on_done(true);
      return SlashDispatchStatus::Handled;
    }
    if (target_sid.empty() && target_log.empty()) {
      showSidebarToast(std::wstring(tr(L"请先打开或发送一个会话后再提交反馈",
                                       L"Start or open a session before submitting feedback")),
                       ToastTone::Neutral);
      if (on_done) on_done(false);
      return SlashDispatchStatus::Rejected;
    }
    clearSessionDraftOnly(target_sid);
    recordSessionFeedback({}, args, target_sid, /*record_audit=*/true, in_out_trimmed, std::move(on_done));
    return SlashDispatchStatus::Handled;
  }

  if (canonical == "goal") {
    if (args.empty()) {
      clearSessionDraftOnly(target_sid);
      if (target_sid == active_session_id_) {
        handleGoalSlashCommand({});
      } else {
        showSidebarToast(std::wstring(tr(L"用法：/goal <目标描述> | /goal pause | resume | clear",
                                         L"Usage: /goal <objective> | /goal pause | resume | clear")),
                         ToastTone::Neutral);
      }
      if (on_done) on_done(true);
      return SlashDispatchStatus::Handled;
    }
    const bool is_sub_ctrl = (args == "pause" || args == "resume" || args == "clear");
    if (args.starts_with("edit ") && trimAscii(std::string_view(args).substr(5)).empty()) {
      showSidebarToast(std::wstring(tr(L"用法：/goal edit <新的目标描述>", L"Usage: /goal edit <objective>")),
                       ToastTone::Neutral);
      if (on_done) on_done(false);
      return SlashDispatchStatus::Rejected;
    }
    if (!is_sub_ctrl && !checkVisionImagesForSession(target_sid, in_out_attachments)) {
      if (on_done) on_done(false);
      return SlashDispatchStatus::Rejected;
    }
    if (is_sub_ctrl) {
      clearSessionDraftOnly(target_sid);
    } else {
      consumeSessionDraftAndAttachments(target_sid);
    }
    if (is_main_composer || target_sid == active_session_id_) {
      handleGoalSlashCommand(args, is_sub_ctrl ? std::vector<std::wstring>{} : std::move(in_out_attachments),
                             /*record_audit=*/true, in_out_trimmed);
      if (!is_main_composer) notifySidechatUsageIfNeeded(target_sid);
      if (on_done) on_done(true);
      return SlashDispatchStatus::Handled;
    }
    dispatchBackgroundGoalCommand(target_sid, target_log, target_cwd, target_preset, args, in_out_trimmed,
                                  is_sub_ctrl ? std::vector<std::wstring>{} : std::move(in_out_attachments),
                                  std::move(on_done));
    return SlashDispatchStatus::Handled;
  }

  if (is_main_composer && canonical == "side" && isSidechatEnabled()) {
    clearSessionDraftOnly(target_sid);
    forkSideSession(std::move(args));
    if (on_done) on_done(true);
    return SlashDispatchStatus::Handled;
  }

  if (is_main_composer && is_bare && canonical == "timeline") {
    clearSessionDraftOnly(target_sid);
    resetTimelineSessionToActiveRoot(active_session_id_);
    openPluginDockTab(L"timeline", std::wstring(tr(L"时间线", L"Timeline")));
    if (on_done) on_done(true);
    return SlashDispatchStatus::Handled;
  }

  // 主区与 Dock 共享 /mcp:<server>:<prompt> [args] 异步 RPC 展开，避免阻塞 UI 线程
  if (is_mcp_cmd && plugin_mgr_) {
    if (auto mcp_svc = plugin_mgr_->services().get<plugin::McpManagerService>()) {
      const std::string spec =
          in_out_trimmed.substr(5, ws_pos == std::string::npos ? std::string::npos : (ws_pos - 5));
      const size_t colon = spec.find(':');
      if (colon != std::string::npos && colon > 0 && colon + 1 < spec.size()) {
        const std::string srv = spec.substr(0, colon);
        const std::string pname = spec.substr(colon + 1);
        nlohmann::json jargs = nlohmann::json::object();
        if (!args.empty()) {
          auto parsed = nlohmann::json::parse(args, nullptr, false);
          if (!parsed.is_discarded() && parsed.is_object()) jargs = std::move(parsed);
          else jargs["input"] = args;
        }
        clearSessionDraftOnly(target_sid);
        showSidebarToast(std::wstring(tr(L"正在获取 MCP 提示词…", L"Loading MCP prompt…")), ToastTone::Neutral);
        auto self = shared_from_this();
        pool_.post([self, mcp_svc, srv, pname, jargs = std::move(jargs), target_sid, is_main_composer,
                    use_complementary, cb = std::move(on_done)]() mutable {
          auto expanded = mcp_svc->invokePromptSlashCommand(srv, pname, jargs, self->app_stop_.get_token());
          self->postUi([self, expanded = std::move(expanded), target_sid, is_main_composer,
                        use_complementary, cb = std::move(cb)]() mutable {
            if (!expanded) {
              self->showSidebarToast(utf::utf8ToWide("MCP Prompt 失败: " + expanded.error().message),
                                     ToastTone::Warning);
              if (cb) cb(false);
              return;
            }
            if (is_main_composer || target_sid == self->active_session_id_) {
              self->dispatchPromptTurn(std::move(expanded.value()), {}, use_complementary);
              if (!is_main_composer) self->notifySidechatUsageIfNeeded(target_sid);
              if (cb) cb(true);
            } else {
              self->deliverBackgroundSessionMessage(target_sid, std::move(expanded.value()), {}, std::move(cb));
            }
          }, el::PostScope::Recompose);
        });
        return SlashDispatchStatus::Handled;
      }
    }
  }

  // 非内置插件斜杠命令派发（区分本地即时执行与提示词模板改写）
  if (reg_spec.has_value() && !reg_spec->builtin && slash_commands_) {
    const bool is_timeline_slash = (reg_spec->name == "timeline");
    agent::SessionRef sref{target_sid, target_cwd, 0, isPlanModeForSession(target_sid)};
    if (auto dispatched = slash_commands_->tryDispatch(in_out_trimmed, sref); dispatched.has_value()) {
      if (!*dispatched) {
        showSidebarToast(utf::utf8ToWide(dispatched->error().message), ToastTone::Warning);
        if (on_done) on_done(false);
        return SlashDispatchStatus::Rejected;
      }
      if (is_main_composer && is_timeline_slash) {
        resetTimelineSessionToActiveRoot(active_session_id_);
        openPluginDockTab(L"timeline", std::wstring(tr(L"时间线", L"Timeline")));
      }
      if (dispatched->value().kind == agent::SlashCommandOutcome::Kind::HandledLocally) {
        clearSessionDraftOnly(target_sid);
        const std::wstring msg_w = utf::utf8ToWide(dispatched->value().message_or_prompt);
        if (!msg_w.empty()) showSidebarToast(msg_w, ToastTone::Neutral);
        if (on_done) on_done(true);
        return SlashDispatchStatus::Handled;
      }
      in_out_trimmed = dispatched->value().message_or_prompt;
    }
  }

  return SlashDispatchStatus::NotSlashOrPassThrough;
}

void AppController::dispatchBackgroundGoalCommand(const std::string& sid,
                                                  const std::filesystem::path& target_log,
                                                  const std::string& target_cwd,
                                                  const std::string& target_preset,
                                                  const std::string& args,
                                                  const std::string& raw_input,
                                                  std::vector<std::wstring> attachments,
                                                  std::function<void(bool)> on_done) {
  const bool is_pause = (args == "pause");
  const bool is_resume = (args == "resume");
  const bool is_clear = (args == "clear");
  const bool is_edit = args.starts_with("edit ");
  const std::string edit_objective = is_edit ? trimAscii(std::string_view(args).substr(5)) : std::string{};
  const llm::ModelSelection target_sel = modelSelectionForSession(sid);
  const compat::NativeUiConfig cfg = config_;
  auto self = shared_from_this();

  auto makeBgGuard = [self](const std::string& s, const std::filesystem::path& lp) {
    if (self->session_mgr_) self->session_mgr_->pinSession(s);
    if (self->bus_) self->bus_->publish(agent::BackgroundTurnStateNotice{s, true});
    return BgTurnDriveGuard([self, s, lp]() {
      if (self->session_mgr_) self->session_mgr_->unpinSession(s);
      if (self->bus_) self->bus_->publish(agent::BackgroundTurnStateNotice{s, false});
      if (!lp.empty()) self->invalidateCachedSessionIndex(lp);
      self->postUi([self, s]() { self->invalidateCachedTailView(s); }, el::PostScope::Recompose);
    });
  };

  // 后台 /goal pause 与 clear 经 goalStrandFor 原子写入目标变更与审计并立即取消运行轮次
  if (is_pause || is_clear) {
    goalStrandFor(sid)->post([self, sid, target_log, is_pause, raw_input, cb = std::move(on_done)]() mutable {
      const int64_t now_ms = nowEpochMs();
      const std::string sub = is_pause ? "pause" : "clear";
      const std::string done_txt = is_pause ? "Goal paused" : "Goal cleared";
      auto buildBatch = [is_pause, now_ms, sub, done_txt, raw_input](
                            const std::optional<agent::GoalRecord>& cur,
                            compat::SessionSeq start_seq) -> std::vector<compat::SessionEvent> {
        if (!cur.has_value()) return {};
        if (is_pause && cur->status != "active") return {};
        agent::GoalRecord next = *cur;
        next.status = is_pause ? "paused" : "cancelled";
        ++next.revision;
        next.updated_at_ms = std::max(next.updated_at_ms, now_ms);
        nlohmann::json goal_data = is_pause ? agent::buildGoalChangeSnapshotData("pause", next, next.updated_at_ms)
                                            : agent::buildGoalClearData(next, next.updated_at_ms);
        auto audit = makeCommandAuditEvents(start_seq, next.updated_at_ms, {}, "goal", sub, raw_input, true, done_txt);
        compat::SessionSeq gseq = (start_seq == 0) ? 0 : (start_seq + 1);
        if (start_seq != 0) audit[1].seq = start_seq + 2;
        return {std::move(audit[0]), compat::SessionEvent{"goal/change", gseq, next.updated_at_ms, std::move(goal_data)},
                std::move(audit[1])};
      };
      auto notifyResult = [self, sid, is_pause, cb = std::move(cb)](bool ok, bool had_valid) mutable {
        self->postUi([self, sid, is_pause, ok, had_valid, cb = std::move(cb)]() mutable {
          if (ok) self->invalidateCachedTailView(sid);
          if (!had_valid) {
            self->showSidebarToast(std::wstring(self->tr(L"当前没有可操作的目标", L"No active goal to update")),
                                   ToastTone::Neutral);
          } else if (!ok) {
            self->showSidebarToast(std::wstring(self->tr(L"目标状态更新失败，请稍后重试", L"Failed to update goal state")),
                                   ToastTone::Warning);
          } else {
            self->showSidebarToast(
                is_pause ? std::wstring(self->tr(L"已暂停目标", L"Goal paused"))
                         : std::wstring(self->tr(L"已清除目标", L"Goal cleared")),
                ToastTone::Neutral);
          }
          if (cb) cb(ok);
        }, el::PostScope::Recompose);
      };
      auto applyLive = [&](const std::shared_ptr<agent::AgentLoop>& live) {
        bool had_valid = false;
        auto r = live->mutateGoalEventBatch([&](const std::optional<agent::GoalRecord>& cur) {
          auto batch = buildBatch(cur, 0);
          had_valid = !batch.empty();
          return batch;
        });
        const bool ok = r.ok() && r.value();
        if (ok) {
          live->cancel({agent::AgentCancelCause::Kind::User, is_pause ? "goal paused" : "goal cleared"});
          const auto touched = !live->logPath().empty() ? live->logPath() : target_log;
          if (!touched.empty()) self->invalidateCachedSessionIndex(touched);
        }
        notifyResult(ok, had_valid);
      };
      if (auto live = self->findLiveAgentFor(sid)) {
        applyLive(live);
        return;
      }
      if (target_log.empty() || !self->session_store_) {
        notifyResult(false, false);
        return;
      }
      self->sessionStrandFor(sid)->post([self, sid, target_log, is_pause, buildBatch,
                                         notifyResult = std::move(notifyResult)]() mutable {
        if (auto live2 = self->findLiveAgentFor(sid)) {
          bool had_valid = false;
          auto r = live2->mutateGoalEventBatch([&](const std::optional<agent::GoalRecord>& cur) {
            auto batch = buildBatch(cur, 0);
            had_valid = !batch.empty();
            return batch;
          });
          const bool ok = r.ok() && r.value();
          if (ok) {
            live2->cancel({agent::AgentCancelCause::Kind::User, is_pause ? "goal paused" : "goal cleared"});
            const auto touched = !live2->logPath().empty() ? live2->logPath() : target_log;
            if (!touched.empty()) self->invalidateCachedSessionIndex(touched);
          }
          notifyResult(ok, had_valid);
          return;
        }
        std::vector<compat::SessionEvent> goal_evs;
        (void)self->session_store_->scanSession(target_log, [&](compat::SessionEvent&& ev) {
          if (ev.type == "goal/change" || ev.type == "goal/update" ||
              ev.type == agent::kGoalCriteriaEventType || ev.type == "user/message") {
            goal_evs.push_back(std::move(ev));
          }
          return true;
        });
        const auto cur = agent::reconstructActiveGoal(goal_evs);
        bool ok = false;
        bool had_valid = false;
        if (auto wh = self->session_store_->openForWrite(target_log); wh) {
          auto batch = buildBatch(cur, wh.value().nextSeq());
          had_valid = !batch.empty();
          if (had_valid) {
            ok = wh.value().appendEvents(std::move(batch)).ok();
            if (ok) self->invalidateCachedSessionIndex(target_log);
          }
          wh.value().close();
        }
        notifyResult(ok, had_valid);
      });
    });
    return;
  }

  // 后台 /goal resume / edit / <objective>：在 sessionStrandFor(sid) 内串行挂载并同批原子落盘审计事件
  sessionStrandFor(sid)->post(
      [self, sid, target_log, target_cwd, target_preset, target_sel, cfg, is_resume, is_edit,
       edit_objective, objective = args, raw_input, atts = std::move(attachments), makeBgGuard,
       cb = std::move(on_done)]() mutable {
        auto attached = self->attachExistingAgentOnStrand(sid, target_log, target_cwd, target_preset, target_sel, cfg);
        if (!attached) {
          const std::wstring err = utf::utf8ToWide(attached.error().message);
          self->postUi([self, err, cb = std::move(cb)]() mutable {
            self->showSidebarToast(err, ToastTone::Warning);
            if (cb) cb(false);
          }, el::PostScope::Recompose);
          return;
        }
        auto loop = attached.value();
        const std::filesystem::path eff_log = !loop->logPath().empty() ? loop->logPath() : target_log;
        const int64_t now_ms = nowEpochMs();

        if (is_resume) {
          std::optional<agent::GoalRecord> resumed;
          auto r = loop->mutateGoalEventBatch(
              [&](const std::optional<agent::GoalRecord>& cur) -> std::vector<compat::SessionEvent> {
                if (!cur.has_value() || (cur->status != "paused" && cur->status != "blocked") ||
                    cur->rounds_used >= cur->max_rounds) {
                  return {};
                }
                agent::GoalRecord merged = *cur;
                merged.status = "active";
                ++merged.revision;
                merged.updated_at_ms = std::max(merged.updated_at_ms, now_ms);
                resumed = merged;
                auto audit = makeCommandAuditEvents(0, merged.updated_at_ms, {}, "goal", "resume", raw_input,
                                                    true, "Goal resumed");
                return {std::move(audit[0]),
                        compat::SessionEvent{"goal/change", 0, merged.updated_at_ms,
                                             agent::buildGoalChangeSnapshotData("resume", merged, merged.updated_at_ms)},
                        std::move(audit[1])};
              });
          const bool ok = r.ok() && r.value() && resumed.has_value();
          if (!ok) {
            self->postUi([self, cb = std::move(cb)]() mutable {
              self->showSidebarToast(std::wstring(self->tr(L"当前没有可恢复的暂停目标", L"No paused goal to resume")),
                                     ToastTone::Neutral);
              if (cb) cb(false);
            }, el::PostScope::Recompose);
            return;
          }
          loop->setGoalArmed(true);
          const bool en_ui = self->liveProjectionPrefs().english;
          const std::string wake_msg =
              (en_ui ? "Continue working on the current goal: " : "继续推进当前目标：") + resumed->objective;
          (void)loop->enqueueMessageWithSource(wake_msg, {{"kind", "user"}}, agent::InboxTarget::NextTurn, {});
          self->postUi([self, sid, cb = std::move(cb)]() mutable {
            self->notifySidechatUsageIfNeeded(sid);
            if (cb) cb(true);
          }, el::PostScope::Recompose);
          if (loop->status() == agent::AgentStatus::Idle && !self->app_stop_.stop_requested()) {
            auto guard = makeBgGuard(sid, eff_log);
            while (!self->app_stop_.stop_requested() && !loop->wasLastTurnCancelled() && loop->hasPendingTurnWork()) {
              if (!loop->runPendingTurns(self->app_stop_.get_token())) break;
            }
          } else {
            if (!eff_log.empty()) self->invalidateCachedSessionIndex(eff_log);
            self->postUi([self, sid]() { self->invalidateCachedTailView(sid); }, el::PostScope::Recompose);
          }
          return;
        }

        const std::string target_obj = is_edit ? edit_objective : objective;
        auto r = loop->mutateGoalEventBatch(
            [&](const std::optional<agent::GoalRecord>& cur) -> std::vector<compat::SessionEvent> {
              agent::GoalRecord merged;
              std::string op_used = "create";
              if (cur.has_value() && cur->status != "completed") {
                merged = *cur;
                merged.objective = target_obj;
                ++merged.revision;
                merged.updated_at_ms = std::max(merged.updated_at_ms, now_ms);
                op_used = "edit";
              } else {
                merged.id = "goal-" + crypto::randomUuidV4().substr(0, 8);
                merged.objective = target_obj;
                merged.status = "active";
                merged.revision = 1;
                merged.rounds_used = 0;
                merged.max_rounds = agent::kDefaultMaxGoalRounds;
                merged.created_at_ms = now_ms;
                merged.updated_at_ms = now_ms;
              }
              auto audit = makeCommandAuditEvents(0, merged.updated_at_ms, {}, "goal", objective, raw_input, true,
                                                  op_used == "edit" ? "Goal updated" : "Goal created");
              std::vector<compat::SessionEvent> batch;
              batch.push_back(std::move(audit[0]));
              batch.push_back({"goal/change", 0, merged.updated_at_ms,
                               agent::buildGoalChangeSnapshotData(op_used, merged, merged.updated_at_ms)});
              if (!merged.criteria.empty()) {
                compat::SessionEvent cev;
                cev.type = std::string(agent::kGoalCriteriaEventType);
                cev.time_ms = merged.updated_at_ms;
                cev.ignorable = true;
                cev.data = agent::buildGoalCriteriaEventData(merged, merged.updated_at_ms);
                batch.push_back(std::move(cev));
              }
              batch.push_back(std::move(audit[1]));
              return batch;
            });
        const bool ok = r.ok() && r.value();
        if (!ok) {
          self->postUi([self, cb = std::move(cb)]() mutable {
            self->showSidebarToast(std::wstring(self->tr(L"目标保存失败，请稍后重试", L"Failed to save goal")),
                                   ToastTone::Warning);
            if (cb) cb(false);
          }, el::PostScope::Recompose);
          return;
        }

        const bool should_enqueue = !is_edit || !atts.empty();
        if (should_enqueue) {
          loop->setGoalArmed(true);
          auto extra_blocks = self->encodeAttachmentBlocks(atts, loop->options().selection);
          (void)loop->enqueueMessageWithSource(target_obj, {{"kind", "user"}}, agent::InboxTarget::NextTurn,
                                               std::move(extra_blocks));
        }
        self->postUi([self, sid, cb = std::move(cb)]() mutable {
          self->notifySidechatUsageIfNeeded(sid);
          if (cb) cb(true);
        }, el::PostScope::Recompose);

        if (should_enqueue && loop->status() == agent::AgentStatus::Idle && !self->app_stop_.stop_requested()) {
          auto guard = makeBgGuard(sid, eff_log);
          while (!self->app_stop_.stop_requested() && !loop->wasLastTurnCancelled() && loop->hasPendingTurnWork()) {
            if (!loop->runPendingTurns(self->app_stop_.get_token())) break;
          }
        } else {
          if (!eff_log.empty()) self->invalidateCachedSessionIndex(eff_log);
          self->postUi([self, sid]() { self->invalidateCachedTailView(sid); }, el::PostScope::Recompose);
        }
      });
}

void AppController::deliverBackgroundSessionMessage(const std::string& sid,
                                                    std::string message,
                                                    std::vector<std::wstring> attachments,
                                                    std::function<void(bool)> on_done,
                                                    bool use_complementary) {
  std::filesystem::path target_log;
  std::string target_cwd = utf::wideToUtf8(active_workspace_w_);
  std::string target_preset = active_session_preset_id_;
  for (const auto& r : sessions_) {
    if (r.id == sid) {
      target_log = r.log_path;
      if (!r.cwd.empty()) target_cwd = r.cwd;
      if (!r.agent_preset.empty()) target_preset = r.agent_preset;
      break;
    }
  }
  const llm::ModelSelection target_sel = modelSelectionForSession(sid);
  const compat::NativeUiConfig cfg = config_;
  auto self = shared_from_this();

  sessionStrandFor(sid)->post(
      [self, sid, target_log, target_cwd, target_preset, target_sel, cfg,
       msg = std::move(message), atts = std::move(attachments), cb = std::move(on_done),
       use_complementary]() mutable {
        auto attached = self->attachExistingAgentOnStrand(sid, target_log, target_cwd, target_preset, target_sel, cfg);
        if (!attached) {
          const std::wstring err = utf::utf8ToWide(attached.error().message);
          self->postUi([self, err, cb = std::move(cb)]() mutable {
            self->showSidebarToast(
                std::wstring(self->tr(L"无法向目标会话投递消息: ", L"Failed to deliver message to session: ")) + err,
                ToastTone::Warning);
            if (cb) cb(false);
          }, el::PostScope::Recompose);
          return;
        }
        auto loop = attached.value();
        const std::filesystem::path eff_log = !loop->logPath().empty() ? loop->logPath() : target_log;
        auto extra_blocks = self->encodeAttachmentBlocks(atts, loop->options().selection);
        const bool running_now = (loop->status() != agent::AgentStatus::Idle) || loop->isActivelyRunning();
        const bool prefer_steer = (cfg.busy_enter_behavior == "steer");
        const bool actual_steer = running_now && (use_complementary ? !prefer_steer : prefer_steer);
        const auto target = actual_steer ? agent::InboxTarget::Steering : agent::InboxTarget::NextTurn;
        (void)loop->enqueueMessage(std::move(msg), target, std::move(extra_blocks));

        self->postUi([self, sid, cb = std::move(cb)]() mutable {
          self->notifySidechatUsageIfNeeded(sid);
          if (cb) cb(true);
        }, el::PostScope::Recompose);

        if (loop->status() == agent::AgentStatus::Idle && !self->app_stop_.stop_requested()) {
          if (self->session_mgr_) self->session_mgr_->pinSession(sid);
          if (self->bus_) self->bus_->publish(agent::BackgroundTurnStateNotice{sid, true});
          BgTurnDriveGuard guard([self, sid, eff_log]() {
            if (self->session_mgr_) self->session_mgr_->unpinSession(sid);
            if (self->bus_) self->bus_->publish(agent::BackgroundTurnStateNotice{sid, false});
            if (!eff_log.empty()) self->invalidateCachedSessionIndex(eff_log);
            self->postUi([self, sid]() { self->invalidateCachedTailView(sid); }, el::PostScope::Recompose);
          });
          while (!self->app_stop_.stop_requested() && !loop->wasLastTurnCancelled() && loop->hasPendingTurnWork()) {
            if (!loop->runPendingTurns(self->app_stop_.get_token())) break;
          }
        } else {
          if (!eff_log.empty()) self->invalidateCachedSessionIndex(eff_log);
          self->postUi([self, sid]() { self->invalidateCachedTailView(sid); }, el::PostScope::Recompose);
        }
      });
}

void AppController::sendToSession(std::string_view session_id,
                                  std::string message,
                                  std::vector<std::wstring> attachments,
                                  std::function<void(bool)> on_done,
                                  bool use_complementary) {
  if (update_install_locked_) {
    showSidebarToast(std::wstring(tr(L"正在准备重启安装更新…", L"Preparing to restart for update…")),
                     ToastTone::Warning);
    if (on_done) on_done(false);
    return;
  }
  std::string trimmed = trimAscii(message);
  if (session_id.empty() || (trimmed.empty() && attachments.empty())) {
    if (on_done) on_done(false);
    return;
  }

  const std::string sid(session_id);
  if (isReadOnlySubagentSession(sid)) {
    showSidebarToast(std::wstring(tr(L"子代理委派历史为只读会话，请在主会话中继续指令交互",
                                     L"Subagent transcripts are read-only. Continue in the parent session.")),
                     ToastTone::Warning);
    if (on_done) on_done(false);
    return;
  }

  const auto status = dispatchSlashCommandForSession(
      sid, /*is_main_composer=*/false, use_complementary, trimmed, attachments, on_done);
  if (status != SlashDispatchStatus::NotSlashOrPassThrough) return;

  if (!checkVisionImagesForSession(sid, attachments)) {
    if (on_done) on_done(false);
    return;
  }
  consumeSessionDraftAndAttachments(sid);

  if (sid == active_session_id_) {
    dispatchPromptTurn(std::move(trimmed), std::move(attachments), use_complementary);
    notifySidechatUsageIfNeeded(sid);
    if (on_done) on_done(true);
    return;
  }
  deliverBackgroundSessionMessage(sid, std::move(trimmed), std::move(attachments), std::move(on_done), use_complementary);
}

}  // namespace dsh::ui
