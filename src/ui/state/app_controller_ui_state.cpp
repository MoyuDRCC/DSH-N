#include "ui/state/app_controller.h"

#include "ui/widgets/markdown_image_cache.h"
#include "ui/views/plugins/cua_pip_window.h"

#include "agent/agent_loop.h"
#include "agent/multi/schedule_service.h"
#include "agent/multi/session_turn_pump.h"
#include "agent/multi/team_service.h"
#include "agent/preset_registry.h"
#include "agent/session_manager.h"
#include "agent/subagent_events.h"
#include "base/crypto.h"
#include "base/log.h"
#include "base/time_utils.h"
#include "compat/attachments.h"
#include "compat/paths.h"
#include "compat/session_store.h"
#include "exec/runtime/job_manager.h"
#include "exec/runtime/sandbox_runner.h"
#include "exec/tools/builtin_tools.h"
#include "exec/tools/office_tools.h"
#include "exec/world/local_world.h"
#include "exec/world/observed_files.h"
#include "exec/world/world_registry.h"
#include "plugin/builtins/builtin_plugins.h"
#include "plugin/builtins/telemetry_otel_plugin.h"
#include "plugin/desktop/desktop_builtins.h"
#include "plugin/services/action_cards_service.h"
#include "plugin/services/connector_account_service.h"
#include "ui/model/session_projector.h"
#include "ui/state/connectors_controller.h"
#include "ui/state/dock_file_ops.h"
#include "ui/state/session_log_ops.h"
#include "ui/theme/dsh_theme.h"
#include "ui/theme/shortcut_catalog.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwctype>
#include <fstream>

#ifdef _WIN32
#  include <malloc.h>
#  include <windows.h>
#  include <shellapi.h>
#endif
#include "ui/state/app_controller_internal.h"

namespace dsh::ui {

void AppController::openDockTab(std::wstring_view kind, std::wstring_view title) {
  openPluginDockTab(kind, title);
}

void AppController::openForgeChangeRequestReview(const std::string& url, const std::wstring& title) {
  if (url.empty()) {
    openDockTab(L"forge", title);
    return;
  }
  openForgeReviewTab(url, title);
}

bool AppController::isDockTabVisible(std::wstring_view kind) const {
  if (!isDockVisibleOnCurrentPage()) return false;
  auto dm = dock_state_.dockModel();
  if (!dm) return false;
  const std::wstring k(kind);
  for (const auto& [pid, pane] : dm->state().panes) {
    (void)pid;
    if (!pane.activeTab.valid()) continue;
    if (const auto* tab = dm->findTab(pane.activeTab); tab && tab->kind == k) return true;
  }
  return false;
}

void AppController::toggleDockTab(std::wstring_view kind, std::wstring_view title) {
  if (isDockTabVisible(kind)) {
    setDockOpen(false);
    return;
  }
  openPluginDockTab(kind, title);
}

float AppController::windowWidth() const noexcept {
  if (auto* w = el::currentWindow()) {
    const float ww = w->size().w;
    if (ww > 1.f) return ww;
  }
  return last_window_width_;
}

bool AppController::sendTimelineFollowUp(std::string message_utf8) {
  if (update_install_locked_ || message_utf8.empty() || active_session_id_.empty()) return false;
  // 运行中通过 Steering 在当前步骤后立即注入，空闲时直接发起新轮次
  if (tryEnqueueRunningTurn(message_utf8, agent::InboxTarget::Steering, {})) {
    notifyUiChanged();
    return true;
  }
  dispatchPromptTurn(std::move(message_utf8), {}, false);
  return true;
}

std::wstring AppController::currentModelDisplayName() const {
  const auto sel = activeModelSelection();
  if (providers_) {
    if (auto mdef = providers_->findModelDefinition(sel.provider, sel.model)) {
      if (!mdef->name.empty()) return utf::utf8ToWide(mdef->name);
    }
  }
  return utf::utf8ToWide(sel.model.empty() ? "DeepSeek Chat" : sel.model);
}

bool AppController::currentModelBadge(std::wstring& out_text, std::string& out_tone) const {
  out_text.clear();
  out_tone.clear();
  if (!providers_) return false;
  const auto sel = activeModelSelection();
  if (auto mdef = providers_->findModelDefinition(sel.provider, sel.model)) {
    if (mdef->badge.has_value() && !mdef->badge->empty()) {
      const std::string resolved = mdef->badge->resolve(isEnglish());
      if (!resolved.empty()) {
        out_text = utf::utf8ToWide(resolved);
        out_tone = mdef->badge->tone;
        return true;
      }
    }
  }
  return false;
}

std::wstring AppController::activeWorkspaceDisplayName() const {
  const std::wstring name = formatWorkspaceDisplayLabel(utf::wideToUtf8(active_workspace_w_));
  return name.empty() ? active_workspace_w_ : name;
}

std::wstring AppController::resolveAttachmentImagePath(std::string_view sha256_hex) const {
  if (!att_store_ || sha256_hex.empty()) return {};
  const auto p = att_store_->objectPath(sha256_hex);
  std::error_code ec;
  if (!std::filesystem::exists(p, ec) || ec) return {};
  return p.wstring();
}

bool AppController::hasCredentialRef(std::string_view ref) const {
  if (ref.empty()) return false;
  for (const auto& r : managed_cred_refs_) {
    if (r == ref) return true;
  }
  if (const char* env_v = std::getenv(std::string(ref).c_str()); env_v && *env_v) {
    return true;
  }
  return false;
}

int AppController::textFontSizePx() const noexcept {
  if (config_.font_size == "sm") return 13;
  if (config_.font_size == "md") return 14;
  if (config_.font_size == "lg") return 16;
  const int px = std::atoi(config_.font_size.c_str());
  if (px >= 10 && px <= 22) return px;
  return 14;
}

float AppController::resolvedBodyFontSize() const noexcept {
  return static_cast<float>(textFontSizePx());
}

int AppController::codeFontSizePx() const noexcept {
  return std::clamp(config_.code_font_size, 10, 16);
}

int AppController::terminalFontSizePx() const noexcept {
  return std::clamp(config_.terminal_font_size, 10, 20);
}

std::wstring AppController::resolvedCodeFontFamilyW() const {
  const std::string primary = extractPrimaryFontFamily(config_.code_font_family);
#ifdef _WIN32
  return primary.empty() ? std::wstring(L"Consolas") : utf::utf8ToWide(primary);
#else
  return primary.empty() ? std::wstring(L"Cascadia Mono") : utf::utf8ToWide(primary);
#endif
}

std::wstring AppController::resolvedTerminalFontFamilyW() const {
  const std::string primary = extractPrimaryFontFamily(config_.terminal_font_family);
#ifdef _WIN32
  return primary.empty() ? std::wstring(L"Consolas") : utf::utf8ToWide(primary);
#else
  return primary.empty() ? std::wstring(L"Cascadia Mono") : utf::utf8ToWide(primary);
#endif
}

void AppController::toggleDarkTheme() { setThemePreference(config_.dark_theme ? "light" : "dark"); }
void AppController::setDarkTheme(bool dark) { setThemePreference(dark ? "dark" : "light"); }

// 命令行 --theme 临时覆盖主题，仅作用于当前进程视觉与窗口外观，不改写用户持久化配置
void AppController::setTransientThemeOverride(bool dark) {
  transient_theme_override_ = true;
  config_.dark_theme = dark;
  applyDshThemeTokens(config_.dark_theme, config_.text_font_family, config_.code_font_family);
  if (auto* w = el::currentWindow()) {
    w->setChromeAppearance(config_.dark_theme,
                           config_.dark_theme ? el::Color(0xFF2A2A2Eu) : el::Color(0xFFDCE1EAu));
  }
  if (ui_plugin_host_) ui_plugin_host_->notifyUiContextChanged();
  notifyUiChanged();
}

void AppController::applyCurrentThemeToUi() {
  config_.dark_theme = (config_.theme_preference == "system")
                           ? queryInitialSystemDarkMode()
                           : (config_.theme_preference != "light");
  applyDshThemeTokens(config_.dark_theme, config_.text_font_family, config_.code_font_family);
  if (auto* w = el::currentWindow()) {
    w->setChromeAppearance(config_.dark_theme,
                           config_.dark_theme ? el::Color(0xFF2A2A2Eu) : el::Color(0xFFDCE1EAu));
  }
}

void AppController::setThemePreference(std::string pref) {
  transient_theme_override_ = false;
  config_.theme_preference = std::move(pref);
  applyCurrentThemeToUi();
  if (ui_plugin_host_) ui_plugin_host_->notifyUiContextChanged();
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::toggleDock() { setDockOpen(!dock_state_.isExpanded()); }

void AppController::setDockOpen(bool open) {
  dock_state_.setExpanded(open);
  if (!open) dock_focused_ = false;
  else dock_focused_ = true;
  notifyUiChanged();
}

void AppController::toggleDockFullscreen() {
  dock_state_.setFullscreen(!dock_state_.isFullscreen());
  if (dock_state_.isExpanded()) dock_focused_ = true;
  notifyUiChanged();
}

void AppController::setDockWidth(float width, bool persist) {
  // 按当前窗口宽度动态限幅，保护中间聊天主区至少 400px 且右侧栏不超过 70%
  const float raw_w = el::currentWindow() ? el::currentWindow()->size().w : 0.f;
  const float win_w = (raw_w > 0.f) ? raw_w : 1440.f;
  const float sb_w = sidebar_open_ ? sidebarWidth() : 0.f;
  const float max_w = std::max(300.f, std::min(win_w * 0.70f, win_w - sb_w - 400.f));
  config_.dock_width = std::clamp(width, 300.f, max_w);
  notifyUiChanged();
  if (persist && !splitterLiveDraggingFlag()) persistConfigAsync();
}

void AppController::setChatContentWidth(float width, bool persist) {
  config_.chat_content_width = (width <= 1.f) ? 0.f : std::clamp(width, 640.f, 2400.f);
  notifyUiChanged();
  if (persist) persistConfigAsync();
}

void AppController::saveSessionScrollState(const std::string& session_id, float offset, bool sticking) {
  if (session_id.empty()) return;
  session_scroll_memory_[session_id] = SessionScrollMemory{std::max(0.f, offset), sticking};
}

std::optional<AppController::SessionScrollMemory> AppController::savedSessionScrollState(
    const std::string& session_id) const {
  if (session_id.empty()) return std::nullopt;
  auto it = session_scroll_memory_.find(session_id);
  if (it == session_scroll_memory_.end()) return std::nullopt;
  return it->second;
}

void AppController::setActivePage(MainPage page) {
  if (active_page_ != page) {
    ++navigation_intent_seq_;
    if (page != MainPage::Chat) session_panel_overlay_open_ = false;
  }
  active_page_ = page;
  if (page != MainPage::PluginPage) active_plugin_page_id_.clear();
  publishHostEvent("active_page_changed", buildActivePageJson());
  notifyUiChanged();
}
void AppController::setConversationTab(ConversationTab tab) {
  if (conversation_tab_ == tab) return;
  conversation_tab_ = tab;
  if (tab != ConversationTab::Chat) session_panel_overlay_open_ = false;
  if (tab == ConversationTab::Trajectory) {
    loadActiveTrajectoryAsync();
  } else {
    offloadTrajectoryRowsAsync();
  }
  notifyUiChanged();
}
void AppController::setSettingsOpen(bool open) {
  const bool opening = open && !settings_open_;
  settings_open_ = open;
  if (opening) {
    syncExternalSharedConfigIfNeeded();
    if (account_ctrl_->snapshot().signed_in) refreshAccountDetails();
    if (settings_section_ == SettingsSection::Presets) reloadAgentPresets();
  }
  notifyUiChanged();
}
void AppController::openSettings(SettingsSection section) {
  settings_section_ = section;
  settings_open_ = true;
  syncExternalSharedConfigIfNeeded();
  if (section == SettingsSection::Account && account_ctrl_->snapshot().signed_in) {
    refreshAccountDetails();
  } else if (section == SettingsSection::Presets) {
    reloadAgentPresets();
  }
  notifyUiChanged();
}

void AppController::openSettingsById(const std::string& section_id) {
  // 内置原生分区沿用其既有 id；插件分区来自 settings.section 账本。
  if (section_id == "account") return openSettings(SettingsSection::Account);
  if (section_id == "models") return openSettings(SettingsSection::Models);
  if (section_id == "presets") return openSettings(SettingsSection::Presets);
  if (section_id == "ssh") return openSettings(SettingsSection::Ssh);
  if (section_id == "general") return openSettings(SettingsSection::General);
  if (ui_plugin_host_) {
    for (const auto& entry : ui_plugin_host_->settingsSectionEntries()) {
      if (entry.id != section_id) continue;
      setPluginSettingsSection(entry.id);
      openSettings(SettingsSection::PluginSettings);
      return;
    }
  }
  // 未知 id：上游语义是打开默认分区（通用设置）。
  openSettings(SettingsSection::General);
}

void AppController::setSettingsSection(SettingsSection section) {
  settings_section_ = section;
  const auto& snap = account_ctrl_->snapshot();
  if (section == SettingsSection::Account && snap.signed_in &&
      !snap.balance.has_value() && !snap.loading_balance) {
    refreshAccountDetails();
  } else if (section == SettingsSection::Presets) {
    reloadAgentPresets();
  }
  notifyUiChanged();
}

void AppController::openPluginsPage(std::string focus_plugin_id) {
  // 关闭设置弹窗并切换到主界面插件管理页
  settings_open_ = false;
  ++navigation_intent_seq_;
  active_page_ = MainPage::Plugins;
  active_plugin_page_id_.clear();
  pending_focus_plugin_id_ = std::move(focus_plugin_id);
  syncExternalSharedConfigIfNeeded();
  notifyUiChanged();
}

std::string AppController::consumePendingFocusPluginId() {
  std::string id;
  id.swap(pending_focus_plugin_id_);
  return id;
}

void AppController::toggleExperimentalPlugin(std::string_view key) {
  std::string pid(key);
  if (key == "voice") pid = "voice-input";
  else if (key == "index") pid = "plugin-market";
  else if (key == "review") pid = "auto-review";
  if (plugin_mgr_) {
    setPluginEnabledUi(pid, !plugin_mgr_->isActive(pid));
  }
}

void AppController::setDefaultPermissionMode(std::string mode) {
  // 设置页默认权限仅作用于后续新建会话，不改写当前或已有历史会话
  config_.default_permission_mode = agent::normalizePermissionPreset(mode);
  const auto parsed = agent::sandboxModeForPermissionPreset(config_.default_permission_mode);
  const std::string policy = agent::approvalPolicyForPermissionPreset(config_.default_permission_mode);
  if (world_registry_) world_registry_->setDefaultSandboxMode(parsed);
  if (active_session_id_.empty() && !staged_permission_mode_.has_value()) {
    resolveActiveWorld();
  }
  if (session_mgr_) {
    auto def = session_mgr_->defaultAgentOptions();
    def.permission_preset = config_.default_permission_mode;
    def.sandbox_mode = parsed;
    def.approval_policy = policy;
    session_mgr_->setDefaultAgentOptions(std::move(def));
  }
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setShortcutsModalOpen(bool open) {
  shortcuts_modal_open_ = open;
  if (!open) shortcut_recording_ = false;
  notifyUiChanged();
}

void AppController::setCustomShortcut(std::string command_id, const el::KeyChord& chord) {
  const std::string serialized = serializeKeyChord(chord);
  el::KeyChord def_chord;
  for (const auto& entry : shortcutCatalog()) {
    if (command_id == entry.id) {
      def_chord = entry.default_chord;
      break;
    }
  }
  if (chord == def_chord) {
    config_.custom_shortcuts.erase(command_id);
  } else {
    config_.custom_shortcuts[std::move(command_id)] = serialized;
  }
  applyShortcutBindings();
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::resetCustomShortcut(std::string command_id) {
  config_.custom_shortcuts.erase(command_id);
  applyShortcutBindings();
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::resetAllCustomShortcuts() {
  config_.custom_shortcuts.clear();
  applyShortcutBindings();
  showSidebarToast(std::wstring(tr(L"已恢复默认快捷键", L"Default shortcuts restored")), ToastTone::Success);
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::applyShortcutBindings() {
  applyAppShortcutBindings(shared_from_this());
}

void AppController::openChatLink(std::wstring_view url, std::wstring_view base_dir) {
  if (url.empty()) return;
  const bool is_http = url.starts_with(L"http://") || url.starts_with(L"https://");
  if (is_http) {
    if (config_.link_opening == "sidebar") {
      openBrowserInDock(std::wstring(url));
    } else {
      openExternalPath(url);
    }
    return;
  }

  const bool is_remote = isActiveWorkspaceRemote();
  if (auto parsed = parseMarkdownFileLink(url, is_remote); parsed.has_value()) {
    std::wstring target_path = std::move(parsed->path);
    if (!base_dir.empty()) {
      const bool is_abs_posix = !target_path.empty() && target_path.front() == L'/';
      const std::filesystem::path fs_p(target_path);
      if (is_remote) {
        if (!is_abs_posix) {
          std::wstring joined(base_dir);
          if (!joined.empty() && joined.back() != L'/') joined.push_back(L'/');
          joined += target_path;
          target_path = std::filesystem::path(joined).lexically_normal().generic_wstring();
        }
      } else if (fs_p.is_relative()) {
        target_path = (std::filesystem::path(base_dir) / fs_p).lexically_normal().wstring();
      }
    }
    openWorkspaceFileInDock(target_path, parsed->line);
    return;
  }

  openExternalPath(url);
}

std::wstring AppController::resolveChatInlineCodeLink(int turn, std::wstring_view code) const {
  if (code.empty() || code.size() > 512) return {};
  for (wchar_t c : code) {
    if (std::iswspace(c)) return {};
  }
  const bool is_remote = isActiveWorkspaceRemote();
  auto parsed = parseMarkdownFileLink(code, is_remote);
  if (!parsed || parsed->path.empty()) return {};

  // 将工作区内绝对路径统一剥离工作区前缀，避免 deliverables 绝对路径与 changed_files 相对路径误判重名歧义
  const std::string ws_utf8 = activeWorkspaceUtf8();
  auto canonicalTurnKey = [&](std::wstring_view p) {
    const std::string stripped = stripWorkspacePrefixUtf8(utf::wideToUtf8(p), ws_utf8);
    return normalizeFileLookupKey(utf::utf8ToWide(stripped));
  };

  const std::wstring norm_query = canonicalTurnKey(parsed->path);

  // 1. 优先匹配同轮产出/变更/交付文件（精确路径或唯一文件名匹配）
  std::wstring turn_match;
  std::wstring turn_match_key;
  bool turn_ambiguous = false;
  auto considerCandidate = [&](const std::wstring& cand_path) {
    if (cand_path.empty() || turn_ambiguous) return;
    const std::wstring cand_key = canonicalTurnKey(cand_path);
    const std::wstring leaf_key = normalizeFileLookupKey(extractFileLeafName(cand_path));
    if (cand_key != norm_query && leaf_key != norm_query) return;
    if (turn_match.empty()) {
      turn_match = cand_path;
      turn_match_key = cand_key;
    } else if (turn_match_key != cand_key) {
      turn_ambiguous = true;
    }
  };

  for (const auto& it : active_items_) {
    if (it.turn == turn && it.kind == ChatDisplayItem::Kind::TurnTail) {
      for (const auto& d : it.deliverables) considerCandidate(d.path);
      for (const auto& cf : it.changed_files) considerCandidate(cf.rel_path);
      break;
    }
  }
  if (!turn_ambiguous && !turn_match.empty()) {
    return encodeFileLinkUrl(turn_match, parsed->line);
  }

  // 2. 查当前工作区 O(1) 文件索引（精确相对路径或唯一带扩展名文件名）
  if (std::wstring ws_rel = dock_state_.resolveWorkspaceFileMention(parsed->path); !ws_rel.empty()) {
    return encodeFileLinkUrl(ws_rel, parsed->line);
  }

  // 3. 本地模式下，仅对明确本地盘符/POSIX 绝对路径且含扩展名做探测（拒绝 Windows UNC 路径防 SMB 阻塞 UI 线程）
  if (!is_remote && hasFileExtension(extractFileLeafName(parsed->path))) {
    const std::wstring& p = parsed->path;
#if defined(_WIN32)
    const bool is_safe_local_abs =
        p.size() >= 3 && ((p[0] >= L'a' && p[0] <= L'z') || (p[0] >= L'A' && p[0] <= L'Z')) &&
        p[1] == L':' && (p[2] == L'/' || p[2] == L'\\');
#else
    const bool is_safe_local_abs = !p.empty() && p[0] == L'/';
#endif
    if (is_safe_local_abs) {
      std::error_code ec;
      const auto native_p = compat::toNativeLongPath(std::filesystem::path(p));
      if (std::filesystem::is_regular_file(native_p, ec) && !ec) {
        return encodeFileLinkUrl(p, parsed->line);
      }
    }
  }
  return {};
}

uint64_t AppController::chatInlineCodeResolverKey() const noexcept {
  uint64_t h = chat_view_generation_ * 1099511628211ull;
  h ^= dock_state_.workspaceFilesVersion() + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
  return h;
}

void AppController::setTrajectoryFilter(std::wstring text) { trajectory_filter_ = std::move(text); notifyUiChanged(); }
void AppController::setScheduleFilterStatus(std::wstring status) { schedule_filter_status_ = std::move(status); notifyUiChanged(); }
void AppController::setScheduleSearchQuery(std::wstring q) { schedule_search_query_ = std::move(q); notifyUiChanged(); }
void AppController::setComposerDraft(std::wstring text) { composer_draft_ = std::move(text); notifyUiChanged(); }


}  // namespace dsh::ui
