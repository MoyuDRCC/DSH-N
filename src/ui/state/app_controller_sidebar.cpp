#include "ui/state/app_controller.h"

#include "agent/agent_loop.h"
#include "agent/multi/schedule_service.h"
#include "agent/session_manager.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "ui/state/session_log_ops.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwctype>

#ifdef _WIN32
#  include <windows.h>
#  include <shellapi.h>
#endif

namespace dsh::ui {

namespace {

constexpr size_t kSearchQueryMaxCodeUnits = 500;
constexpr double kSearchDebounceSec = 0.25;

// 清理搜索查询：剔除 NUL 并限制最大 UTF-16 长度（对齐原版 WorkspaceBrowser.tsx sanitizeSearchQuery）
std::wstring sanitizeSearchQuery(std::wstring raw) {
  raw.erase(std::remove(raw.begin(), raw.end(), L'\0'), raw.end());
  if (raw.size() > kSearchQueryMaxCodeUnits) {
    size_t end = kSearchQueryMaxCodeUnits;
    if (raw[end - 1] >= 0xD800 && raw[end - 1] <= 0xDBFF) --end;
    raw.resize(end);
  }
  return raw;
}

}  // namespace

std::wstring AppController::formatRelativeAge(int64_t modified_ms) const {
  if (modified_ms <= 0) return {};
  const int64_t diff_sec = std::max<int64_t>(0, (nowEpochMs() - modified_ms) / 1000);
  if (diff_sec < 60) return std::wstring(tr(L"刚刚", L"now"));
  if (diff_sec < 3600) return std::to_wstring(diff_sec / 60) + std::wstring(tr(L"分钟", L"m"));
  if (diff_sec < 86400) return std::to_wstring(diff_sec / 3600) + std::wstring(tr(L"小时", L"h"));
  if (diff_sec < 86400 * 30) return std::to_wstring(diff_sec / 86400) + std::wstring(tr(L"天", L"d"));
  if (diff_sec < 86400 * 365) {
    return std::to_wstring(std::max<int64_t>(1, diff_sec / (86400 * 30))) + std::wstring(tr(L"个月", L"mo"));
  }
  return std::to_wstring(diff_sec / (86400 * 365)) + std::wstring(tr(L"年", L"y"));
}

std::wstring AppController::formatAbsoluteDateTime(int64_t epoch_ms) const {
  if (epoch_ms <= 0) return {};
  const std::time_t tt = static_cast<std::time_t>(epoch_ms / 1000);
  std::tm local_tm{};
#ifdef _WIN32
  localtime_s(&local_tm, &tt);
#else
  localtime_r(&tt, &local_tm);
#endif
  wchar_t buf[64]{};
  if (isEnglish()) {
    std::swprintf(buf, std::size(buf), L"%04d-%02d-%02d %02d:%02d",
                  local_tm.tm_year + 1900, local_tm.tm_mon + 1, local_tm.tm_mday,
                  local_tm.tm_hour, local_tm.tm_min);
  } else {
    std::swprintf(buf, std::size(buf), L"%d年%d月%d日 %02d:%02d",
                  local_tm.tm_year + 1900, local_tm.tm_mon + 1, local_tm.tm_mday,
                  local_tm.tm_hour, local_tm.tm_min);
  }
  return buf;
}

std::wstring AppController::formatAbbreviatedPath(std::string_view path_utf8) const {
  if (path_utf8.empty()) return {};
  std::string s(path_utf8);
  const char* home = std::getenv("USERPROFILE");
  if (!home || !*home) home = std::getenv("HOME");
  if (home && *home) {
    std::string h(home);
    auto normSlash = [](std::string v) {
      for (char& c : v) {
        if (c == '\\') c = '/';
#ifdef _WIN32
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
      }
      while (v.size() > 1 && v.back() == '/') v.pop_back();
      return v;
    };
    const std::string ns = normSlash(s);
    const std::string nh = normSlash(h);
    if (ns == nh) return L"~";
    if (ns.size() > nh.size() && ns.starts_with(nh) && ns[nh.size()] == '/') {
      std::string tail = s.substr(h.size());
      for (char& c : tail) {
        if (c == '\\') c = '/';
      }
      return utf::utf8ToWide("~" + tail);
    }
  }
  return utf::utf8ToWide(s);
}

void AppController::toggleSidebar() { setSidebarOpen(!sidebar_open_); }

void AppController::setSidebarOpen(bool open) {
  if (sidebar_open_ == open) return;
  sidebar_open_ = open;
  notifyUiChanged();
}

void AppController::toggleSidebarSearch() {
  setSidebarSearchOpen(!sidebar_search_open_);
}

void AppController::setSidebarSearchOpen(bool open) {
  if (sidebar_search_open_ == open) return;
  sidebar_search_open_ = open;
  if (!sidebar_search_open_) {
    setSidebarFilter({});
    return;
  }
  notifyUiChanged();
}

void AppController::setSidebarWidth(float width, bool persist) {
  config_.sidebar_width = std::clamp(width, 264.f, 420.f);
  notifyUiChanged();
  if (persist && !splitterLiveDraggingFlag()) persistConfigAsync();
}

void AppController::setSessionFilterMode(SessionFilterMode mode) {
  session_filter_mode_ = mode;
  rebuildWorkspaceGroups(known_workspaces_);
  notifyUiChanged();
}

void AppController::setSessionGroupMode(SessionGroupMode mode) {
  session_group_mode_ = mode;
  if (mode == SessionGroupMode::WorkspaceTree) config_.sidebar_group_by = "workspace-tree";
  else if (mode == SessionGroupMode::Flat) config_.sidebar_group_by = "flat";
  else config_.sidebar_group_by = "workspace";
  rebuildWorkspaceGroups(known_workspaces_);
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setSessionOrderMode(SessionOrderMode mode) {
  session_order_mode_ = mode;
  config_.sidebar_order_by = (mode == SessionOrderMode::Manual) ? "manual" : "updated";
  rebuildWorkspaceGroups(known_workspaces_);
  notifyUiChanged();
  persistConfigAsync();
}

bool AppController::isSidebarPanelPinned(std::string_view panel_id, bool default_pinned) const noexcept {
  // 对齐原版：插件中心入口固定常驻，不可取消固定
  if (panel_id == "plugins") return true;
  if (default_pinned) {
    return std::find(config_.unpinned_sidebar_panels.begin(),
                     config_.unpinned_sidebar_panels.end(),
                     panel_id) == config_.unpinned_sidebar_panels.end();
  }
  return std::find(config_.pinned_sidebar_panels.begin(),
                   config_.pinned_sidebar_panels.end(),
                   panel_id) != config_.pinned_sidebar_panels.end();
}

void AppController::setSidebarPanelPinned(std::string panel_id, bool pinned) {
  if (panel_id.empty() || panel_id == "plugins") return;
  auto& unpinned = config_.unpinned_sidebar_panels;
  auto& pinned_list = config_.pinned_sidebar_panels;
  unpinned.erase(std::remove(unpinned.begin(), unpinned.end(), panel_id), unpinned.end());
  pinned_list.erase(std::remove(pinned_list.begin(), pinned_list.end(), panel_id), pinned_list.end());
  if (pinned) pinned_list.push_back(std::move(panel_id));
  else unpinned.push_back(std::move(panel_id));
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::showSidebarToast(std::wstring message,
                                     ToastTone tone,
                                     std::string undo_archive_session_id,
                                     bool show_filter_archived,
                                     int duration_ms) {
  SidebarToastNotice notice;
  notice.id = ++sidebar_toast_seq_;
  notice.message = std::move(message);
  notice.tone = tone;
  notice.undo_archive_session_id = std::move(undo_archive_session_id);
  notice.show_filter_archived = show_filter_archived;
  const int64_t ttl_ms = (duration_ms > 0)
                             ? static_cast<int64_t>(duration_ms)
                             : (!notice.undo_archive_session_id.empty() ? 5200 : 3000);
  notice.expires_ms = nowEpochMs() + ttl_ms;
  sidebar_toast_ = std::move(notice);
  notifyUiChanged();
}

void AppController::showActionToast(std::wstring message,
                                    ToastTone tone,
                                    std::wstring action_label,
                                    std::function<void()> on_action,
                                    int duration_ms) {
  SidebarToastNotice notice;
  notice.id = ++sidebar_toast_seq_;
  notice.message = std::move(message);
  notice.tone = tone;
  notice.action_label = std::move(action_label);
  notice.action_callback = std::move(on_action);
  const int64_t ttl_ms = (duration_ms > 0) ? static_cast<int64_t>(duration_ms)
                                           : static_cast<int64_t>(computeToastHoldMs(notice.message.size()));
  notice.expires_ms = nowEpochMs() + ttl_ms;
  sidebar_toast_ = std::move(notice);
  notifyUiChanged();
}

void AppController::dismissSidebarToast() {
  if (!sidebar_toast_.has_value()) return;
  sidebar_toast_.reset();
  notifyUiChanged();
}

void AppController::closeSidebarActionModal() {
  if (sidebar_action_modal_.kind == SidebarModalKind::None) return;
  sidebar_action_modal_ = {};
  notifyUiChanged();
}

void AppController::copyTextWithToast(std::wstring_view text, std::wstring toast_msg) {
  el::platform().setClipboardText(text);
  showSidebarToast(std::move(toast_msg), ToastTone::Success);
}

bool AppController::isSessionRunningLive(const std::string& session_id) const noexcept {
  if (isSessionActivelyExecuting(session_id)) return true;
  for (const auto& r : sessions_) {
    if (r.id == session_id) return r.running_subagents > 0;
  }
  return false;
}

void AppController::setSidebarFilter(std::wstring text) {
  sidebar_filter_ = sanitizeSearchQuery(std::move(text));
  const uint64_t gen = ++sidebar_search_gen_;
  sidebar_search_stop_.request_stop();
  sidebar_search_stop_ = std::stop_source{};
  for (auto& r : sessions_) {
    r.search_snippet.clear();
  }
  // 英文/ASCII 至少 2 字符触发全文检索，CJK/非 ASCII 支持单字检索（对齐原版）
  const bool has_non_ascii = std::any_of(sidebar_filter_.begin(), sidebar_filter_.end(),
                                         [](wchar_t ch) { return ch >= 0x80; });
  sidebar_searching_ = (sidebar_filter_.size() >= 2) || (!sidebar_filter_.empty() && has_non_ascii);
  notifyUiChanged();

  if (sidebar_searching_) {
    // 250ms 防抖后再派发全量日志内容检索，避免连续击键堆积无效磁盘 I/O
    auto self = shared_from_this();
    std::wstring query_copy = sidebar_filter_;
    el::postDelayed(kSearchDebounceSec, [self, gen, query_copy = std::move(query_copy)]() mutable {
      if (self->shut_down_.load(std::memory_order_acquire) || self->sidebar_search_gen_ != gen) return;
      self->runSessionContentSearchAsync(gen, std::move(query_copy));
    });
  }
}

void AppController::runSessionContentSearchAsync(uint64_t search_gen, std::wstring query_w) {
  std::vector<std::pair<std::string, std::filesystem::path>> candidates;
  for (const auto& r : sessions_) {
    if (compat::isHiddenChildOrigin(r.origin) || r.log_path.empty()) continue;
    if (session_filter_mode_ == SessionFilterMode::Active && r.archived) continue;
    if (session_filter_mode_ == SessionFilterMode::Archived && !r.archived) continue;
    candidates.emplace_back(r.id, r.log_path);
  }
  if (candidates.empty()) {
    sidebar_searching_ = false;
    notifyUiChanged();
    return;
  }

  auto self = shared_from_this();
  searchSessionContentsAsync(
      pool_, session_store_, std::move(query_w), std::move(candidates), sidebar_search_stop_.get_token(),
      [self, search_gen](std::string sid, std::wstring wsnip) {
        self->postUi([self, search_gen, sid = std::move(sid), wsnip = std::move(wsnip)]() mutable {
          if (self->sidebar_search_gen_ != search_gen) return;
          for (auto& r : self->sessions_) {
            if (r.id == sid) {
              r.search_snippet = std::move(wsnip);
              break;
            }
          }
        }, el::PostScope::Recompose);
      },
      [self, search_gen]() {
        self->postUi([self, search_gen]() {
          if (self->sidebar_search_gen_ == search_gen) {
            self->sidebar_searching_ = false;
          }
        }, el::PostScope::Recompose);
      });
}

void AppController::toggleWorkspaceGroup(const std::string& key) {
  for (auto& g : workspace_groups_) {
    if (g.key == key) {
      g.expanded = !g.expanded;
      config_.workspace_expanded[key] = g.expanded;
      break;
    }
  }
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setWorkspaceGroupExpanded(const std::string& key, bool expanded) {
  if (key.empty()) return;
  bool changed = false;
  auto eit = config_.workspace_expanded.find(key);
  if (eit == config_.workspace_expanded.end() || eit->second != expanded) {
    config_.workspace_expanded[key] = expanded;
    changed = true;
  }
  for (auto& g : workspace_groups_) {
    if (g.key == key && g.expanded != expanded) {
      g.expanded = expanded;
      changed = true;
      break;
    }
  }
  if (changed) {
    notifyUiChanged();
    persistConfigAsync();
  }
}

const SessionListRow* AppController::resolveLocateTargetSession() const noexcept {
  if (active_session_id_.empty()) return nullptr;
  std::string_view cur = active_session_id_;
  for (int depth = 0; depth < 16 && !cur.empty(); ++depth) {
    auto it = std::find_if(sessions_.begin(), sessions_.end(),
                           [&](const SessionListRow& r) { return r.id == cur; });
    if (it == sessions_.end()) return nullptr;
    // 与侧边栏可见规则一致：跳过隐藏子会话，沿父会话链向上解析至可见主会话
    if (!compat::isHiddenChildOrigin(it->origin)) {
      return (!it->blank || it->id == active_session_id_) ? &(*it) : nullptr;
    }
    cur = it->parent_session_id;
  }
  return nullptr;
}

bool AppController::canLocateActiveSession() const noexcept {
  return resolveLocateTargetSession() != nullptr;
}

void AppController::expandWorkspacePathForSession(const std::string& session_id) {
  if (session_group_mode_ == SessionGroupMode::Flat) return;

  auto it = std::find_if(sessions_.begin(), sessions_.end(),
                         [&](const SessionListRow& r) { return r.id == session_id; });
  if (it == sessions_.end()) return;

  // 查找目标会话所属工作区及其全部祖先目录，仅对实际折叠的分组展开并持久化
  std::string target_group_key;
  std::string target_ws_id;
  std::unordered_map<std::string, std::string> parent_map;
  std::unordered_map<std::string, bool> expanded_map;
  for (const auto& g : workspace_groups_) {
    parent_map[g.key] = g.parent_key;
    expanded_map[g.key] = g.expanded;
    if (target_group_key.empty()) {
      for (size_t idx : g.session_indices) {
        if (sessions_[idx].id == session_id) {
          target_group_key = g.key;
          target_ws_id = g.workspace_id;
          break;
        }
      }
    }
  }
  if (target_group_key.empty()) {
    const std::string cwd_key = it->cwd.empty() ? std::string("__ungrouped__") : normalizeWorkspacePathKey(it->cwd);
    target_group_key = parent_map.contains(cwd_key) ? cwd_key : std::string("__ungrouped__");
  }

  // 若当前启用外部插件侧栏分组模式，同步展开或钻入对应分组（确保「定位当前会话」准确命中）
  revealPluginSidebarGroupForWorkspace(target_ws_id, target_group_key);

  bool expanded_any = false;
  std::string cur = target_group_key;
  while (!cur.empty()) {
    const auto xit = expanded_map.find(cur);
    if (xit == expanded_map.end() || !xit->second) {
      config_.workspace_expanded[cur] = true;
      expanded_any = true;
    }
    auto pit = parent_map.find(cur);
    if (pit == parent_map.end()) break;
    cur = pit->second;
  }
  if (expanded_any) {
    rebuildWorkspaceGroups(known_workspaces_);
    persistConfigAsync();
  }
}

void AppController::locateActiveSession() {
  const SessionListRow* target = resolveLocateTargetSession();
  if (!target) return;
  const std::string target_id = target->id;
  const bool target_archived = target->archived;

  // 若当前归档筛选隐藏了目标会话，自动放宽筛选使其进入列表
  bool filter_changed = false;
  if (target_archived && session_filter_mode_ == SessionFilterMode::Active) {
    session_filter_mode_ = SessionFilterMode::All;
    filter_changed = true;
  } else if (!target_archived && session_filter_mode_ == SessionFilterMode::Archived) {
    session_filter_mode_ = SessionFilterMode::Active;
    filter_changed = true;
  }
  if (filter_changed) {
    rebuildWorkspaceGroups(known_workspaces_);
  }

  expandWorkspacePathForSession(target_id);
  if (!sidebar_open_) sidebar_open_ = true;
  if (sidebar_search_open_) setSidebarSearchOpen(false);
  if (active_page_ != MainPage::Chat) active_page_ = MainPage::Chat;

  reveal_session_id_ = target_id;
  notifyUiChanged();
}

void AppController::revealAndSelectSession(const std::string& session_id) {
  auto it = std::find_if(sessions_.begin(), sessions_.end(),
                         [&](const SessionListRow& r) { return r.id == session_id; });
  if (it == sessions_.end()) return;
  // 已归档会话不可打开：保留搜索视图并弹出原版提示
  if (it->archived) {
    selectSession(session_id);
    return;
  }

  expandWorkspacePathForSession(session_id);
  reveal_session_id_ = session_id;
  setSidebarSearchOpen(false);
  selectSession(session_id);
}

void AppController::acknowledgeSessionReveal(const std::string& session_id) {
  if (reveal_session_id_ == session_id) {
    reveal_session_id_.clear();
    // 在目标行真正挂载并开始滚动定位时启动高亮脉冲，避免侧栏展开过渡期间消耗动画时长
    reveal_flash_session_id_ = session_id;
    reveal_flash_start_ms_ = el::animationNowMs();
  }
}

float AppController::revealFlashProgress(const std::string& session_id, double now_ms) const noexcept {
  if (reveal_flash_start_ms_ < 0.0 || reveal_flash_session_id_ != session_id || el::isReducedMotion()) {
    return 0.f;
  }
  constexpr double kFlashDurationMs = 800.0;
  const double elapsed = now_ms - reveal_flash_start_ms_;
  if (elapsed < 0.0 || elapsed >= kFlashDurationMs) return 0.f;
  const float inv = 1.f - static_cast<float>(elapsed / kFlashDurationMs);
  return inv * inv;
}

void AppController::openRenameWorkspaceModal(const std::string& workspace_key) {
  for (const auto& g : workspace_groups_) {
    if (g.key == workspace_key) {
      sidebar_action_modal_.kind = SidebarModalKind::RenameWorkspace;
      sidebar_action_modal_.target_id = g.workspace_id;
      sidebar_action_modal_.target_key = g.key;
      sidebar_action_modal_.current_name = g.name;
      sidebar_action_modal_.detail = formatAbbreviatedPath(g.path);
      notifyUiChanged();
      return;
    }
  }
}

void AppController::confirmRenameWorkspace(std::wstring new_name) {
  const std::string key = sidebar_action_modal_.target_key;
  const std::string ws_id = sidebar_action_modal_.target_id;
  sidebar_action_modal_ = {};
  while (!new_name.empty() && std::iswspace(new_name.front())) new_name.erase(new_name.begin());
  while (!new_name.empty() && std::iswspace(new_name.back())) new_name.pop_back();
  if (key.empty() || new_name.empty()) {
    notifyUiChanged();
    return;
  }

  const std::string title_utf8 = utf::wideToUtf8(new_name);
  bool found = false;
  for (auto& rec : known_workspaces_) {
    if ((!ws_id.empty() && rec.id == ws_id) || normalizeWorkspacePathKey(rec.path) == key) {
      rec.title = title_utf8;
      rec.updated_at_ms = nowEpochMs();
      workspace_snapshot_.workspaces[rec.id] = rec;
      found = true;
      break;
    }
  }
  if (!found) {
    // 隐式工作区（从会话 cwd 推导）在重命名时自动登记为已知工作区，确保持久化
    for (const auto& g : workspace_groups_) {
      if (g.key == key && !g.path.empty()) {
        compat::WorkspaceRecord rec;
        rec.id = "ws-" + crypto::randomUuidV4().substr(0, 12);
        rec.path = g.path;
        rec.title = title_utf8;
        rec.created_at_ms = g.created_ms > 0 ? g.created_ms : nowEpochMs();
        rec.updated_at_ms = nowEpochMs();
        known_workspaces_.push_back(rec);
        workspace_snapshot_.initialized = true;
        workspace_snapshot_.workspace_ids.push_back(rec.id);
        workspace_snapshot_.workspaces[rec.id] = rec;
        found = true;
        break;
      }
    }
  }
  if (found) {
    rebuildWorkspaceGroups(known_workspaces_);
    persistWorkspaceSnapshotAsync();
    showSidebarToast(std::wstring(tr(L"工作区名称已更新", L"Workspace renamed")), ToastTone::Success);
  } else {
    notifyUiChanged();
  }
}

void AppController::revealWorkspaceInExplorer(const std::string& workspace_path) {
  if (workspace_path.empty() || workspace_path.starts_with("ssh://")) return;
  std::wstring wpath = utf::utf8ToWide(workspace_path);
#ifdef _WIN32
  for (wchar_t& ch : wpath) {
    if (ch == L'/') ch = L'\\';
  }
  std::error_code ec;
  if (!std::filesystem::exists(wpath, ec)) {
    showSidebarToast(std::wstring(tr(L"无法在文件夹中显示", L"Couldn't reveal in folder")),
                     ToastTone::Warning);
    return;
  }
  const HINSTANCE res = ShellExecuteW(nullptr, L"open", wpath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  if (reinterpret_cast<intptr_t>(res) <= 32) {
    showSidebarToast(std::wstring(tr(L"无法在文件夹中显示", L"Couldn't reveal in folder")),
                     ToastTone::Warning);
  }
#else
  std::error_code ec;
  if (!std::filesystem::exists(std::filesystem::path(workspace_path), ec)) {
    showSidebarToast(std::wstring(tr(L"无法在文件夹中显示", L"Couldn't reveal in folder")),
                     ToastTone::Warning);
    return;
  }
  DockWorkbenchState::openExternal(wpath);
#endif
}

std::vector<AppController::DirectoryAppEntry> AppController::detectInstalledDirectoryApps() const {
  // 进程级单次缓存 15+ 常见开发工具探测结果并保存精确可执行路径，避免重复 SearchPathW/stat 及启动时路径失配
  static const std::vector<DirectoryAppEntry> kCachedExternalApps = []() {
    std::vector<DirectoryAppEntry> apps;
#ifdef _WIN32
    auto findExe = [](const wchar_t* name, std::initializer_list<std::wstring> fallbacks) -> std::wstring {
      wchar_t found[MAX_PATH]{};
      if (name && *name && SearchPathW(nullptr, name, nullptr, MAX_PATH, found, nullptr) > 0) {
        return std::wstring(found);
      }
      std::error_code ec;
      for (const auto& p : fallbacks) {
        ec.clear();
        if (!p.empty() && std::filesystem::exists(p, ec) && !ec) return p;
      }
      return {};
    };
    const wchar_t* local_app = _wgetenv(L"LOCALAPPDATA");
    const std::wstring la = local_app ? std::wstring(local_app) : std::wstring{};
    const wchar_t* prog_files = _wgetenv(L"ProgramFiles");
    const std::wstring pf = prog_files ? std::wstring(prog_files) : std::wstring{};
    const wchar_t* prog_x86 = _wgetenv(L"ProgramFiles(x86)");
    const std::wstring pf86 = prog_x86 ? std::wstring(prog_x86) : std::wstring{};

    auto addIf = [&](const char* id, const wchar_t* label, const wchar_t* name,
                     std::initializer_list<std::wstring> fallbacks) {
      std::wstring resolved = findExe(name, fallbacks);
      if (!resolved.empty()) apps.push_back({id, label, std::move(resolved)});
    };

    addIf("vscode", L"VS Code", L"code.cmd",
          {la + L"\\Programs\\Microsoft VS Code\\Code.exe", pf + L"\\Microsoft VS Code\\Code.exe"});
    addIf("cursor", L"Cursor", L"cursor.cmd", {la + L"\\Programs\\cursor\\Cursor.exe"});
    addIf("windsurf", L"Windsurf", L"windsurf.cmd", {la + L"\\Programs\\Windsurf\\Windsurf.exe"});
    addIf("zed", L"Zed", L"zed.exe", {la + L"\\Programs\\Zed\\Zed.exe"});
    addIf("vs", L"Visual Studio", L"devenv.exe",
          {pf + L"\\Microsoft Visual Studio\\18\\Community\\Common7\\IDE\\devenv.exe",
           pf + L"\\Microsoft Visual Studio\\2022\\Community\\Common7\\IDE\\devenv.exe",
           pf + L"\\Microsoft Visual Studio\\2022\\Professional\\Common7\\IDE\\devenv.exe"});
    addIf("rider", L"JetBrains Rider", L"rider64.exe", {la + L"\\Programs\\Rider\\bin\\rider64.exe"});
    addIf("clion", L"JetBrains CLion", L"clion64.exe", {la + L"\\Programs\\CLion\\bin\\clion64.exe"});
    addIf("idea", L"IntelliJ IDEA", L"idea64.exe",
          {la + L"\\Programs\\IntelliJ IDEA Ultimate\\bin\\idea64.exe",
           la + L"\\Programs\\IntelliJ IDEA Community Edition\\bin\\idea64.exe"});
    addIf("pycharm", L"PyCharm", L"pycharm64.exe",
          {la + L"\\Programs\\PyCharm\\bin\\pycharm64.exe",
           la + L"\\Programs\\PyCharm Community Edition\\bin\\pycharm64.exe"});
    addIf("webstorm", L"WebStorm", L"webstorm64.exe", {la + L"\\Programs\\WebStorm\\bin\\webstorm64.exe"});
    addIf("sublime", L"Sublime Text", L"subl.exe",
          {pf + L"\\Sublime Text\\sublime_text.exe", pf + L"\\Sublime Text 3\\sublime_text.exe"});
    addIf("wt", L"Windows Terminal", L"wt.exe", {la + L"\\Microsoft\\WindowsApps\\wt.exe"});
    addIf("pwsh", L"PowerShell 7", L"pwsh.exe", {pf + L"\\PowerShell\\7\\pwsh.exe"});
    addIf("gitbash", L"Git Bash", nullptr,
          {pf + L"\\Git\\git-bash.exe", pf86 + L"\\Git\\git-bash.exe"});
#endif
    return apps;
  }();

  std::vector<DirectoryAppEntry> out;
  out.reserve(1 + kCachedExternalApps.size());
  out.push_back({"explorer", std::wstring(tr(L"在文件夹显示", L"Show in Folder")), {}});
  out.insert(out.end(), kCachedExternalApps.begin(), kCachedExternalApps.end());
  return out;
}

void AppController::openWorkspaceInApp(const std::string& app_id, const std::string& workspace_path) {
  if (workspace_path.empty() || workspace_path.starts_with("ssh://")) return;
  if (app_id == "explorer") {
    revealWorkspaceInExplorer(workspace_path);
    return;
  }
#ifdef _WIN32
  std::wstring wpath = utf::utf8ToWide(workspace_path);
  for (wchar_t& ch : wpath) {
    if (ch == L'/') ch = L'\\';
  }
  std::error_code ec;
  if (!std::filesystem::exists(wpath, ec)) {
    showSidebarToast(std::wstring(tr(L"目录不存在，无法打开", L"Directory not found")), ToastTone::Warning);
    return;
  }
  std::wstring exe;
  for (const auto& entry : detectInstalledDirectoryApps()) {
    if (entry.id == app_id) {
      exe = entry.exe_path;
      break;
    }
  }
  if (exe.empty()) return;

  const std::wstring quoted = L"\"" + wpath + L"\"";
  std::wstring args = quoted;
  if (app_id == "wt") args = L"-d " + quoted;
  else if (app_id == "pwsh") args = L"-NoExit -WorkingDirectory " + quoted;
  else if (app_id == "gitbash") args = L"--cd=" + quoted;

  // .cmd/.bat 包装脚本以 SW_HIDE 启动避免闪现黑色控制台窗口
  std::wstring low_exe = exe;
  for (wchar_t& c : low_exe) c = static_cast<wchar_t>(std::towlower(c));
  const int show_cmd = (low_exe.ends_with(L".cmd") || low_exe.ends_with(L".bat")) ? SW_HIDE : SW_SHOWNORMAL;

  const HINSTANCE res = ShellExecuteW(nullptr, L"open", exe.c_str(), args.c_str(), wpath.c_str(), show_cmd);
  if (reinterpret_cast<intptr_t>(res) <= 32) {
    showSidebarToast(std::wstring(tr(L"打开外部应用失败", L"Failed to open external app")), ToastTone::Warning);
  }
#endif
}

void AppController::openDeleteWorkspaceModal(const std::string& workspace_key) {
  for (const auto& g : workspace_groups_) {
    if (g.key == workspace_key) {
      sidebar_action_modal_.kind = SidebarModalKind::DeleteWorkspace;
      sidebar_action_modal_.target_id = g.workspace_id;
      sidebar_action_modal_.target_key = g.key;
      sidebar_action_modal_.current_name = g.name;
      sidebar_action_modal_.detail = formatAbbreviatedPath(g.path);
      notifyUiChanged();
      return;
    }
  }
}

void AppController::confirmDeleteWorkspace() {
  const std::string key = sidebar_action_modal_.target_key;
  const std::string ws_id = sidebar_action_modal_.target_id;
  sidebar_action_modal_ = {};
  if (key.empty()) {
    notifyUiChanged();
    return;
  }

  std::string removed_id = ws_id;
  known_workspaces_.erase(
      std::remove_if(known_workspaces_.begin(), known_workspaces_.end(),
                     [&](const compat::WorkspaceRecord& rec) {
                       const bool match = (!ws_id.empty() && rec.id == ws_id) ||
                                          normalizeWorkspacePathKey(rec.path) == key;
                       if (match && removed_id.empty()) removed_id = rec.id;
                       return match;
                     }),
      known_workspaces_.end());
  if (!removed_id.empty()) {
    auto& ids = workspace_snapshot_.workspace_ids;
    ids.erase(std::remove(ids.begin(), ids.end(), removed_id), ids.end());
    workspace_snapshot_.workspaces.erase(removed_id);
    if (workspace_snapshot_.default_workspace_id == removed_id) {
      workspace_snapshot_.default_workspace_id =
          ids.empty() ? std::nullopt : std::optional<std::string>(ids.front());
    }
  }

  // 对齐原版：移除工作区记录但保留目录文件与会话历史，其会话归入「未分组」而非归档
  workspace_snapshot_.initialized = true;
  config_.workspace_expanded.erase(key);
  config_.manual_session_orders.erase(key);
  rebuildWorkspaceGroups(known_workspaces_);
  persistWorkspaceSnapshotAsync();
  persistConfigAsync();
  showSidebarToast(std::wstring(tr(L"已删除工作区", L"Workspace removed")), ToastTone::Neutral);
}

void AppController::reorderWorkspace(const std::string& src_key,
                                     const std::string& target_key,
                                     bool insert_after) {
  if (src_key.empty() || target_key.empty() || src_key == target_key) return;
  auto ensureKnown = [&](const std::string& k) {
    for (const auto& rec : known_workspaces_) {
      if (normalizeWorkspacePathKey(rec.path) == k) return;
    }
    for (const auto& g : workspace_groups_) {
      if (g.key == k && !g.path.empty()) {
        compat::WorkspaceRecord rec;
        rec.id = "ws-" + crypto::randomUuidV4().substr(0, 12);
        rec.path = g.path;
        rec.title = utf::wideToUtf8(g.name);
        rec.created_at_ms = g.created_ms > 0 ? g.created_ms : nowEpochMs();
        rec.updated_at_ms = nowEpochMs();
        known_workspaces_.push_back(rec);
        workspace_snapshot_.initialized = true;
        workspace_snapshot_.workspaces[rec.id] = rec;
        return;
      }
    }
  };
  ensureKnown(src_key);
  ensureKnown(target_key);

  auto findIdx = [&](const std::string& k) -> size_t {
    for (size_t i = 0; i < known_workspaces_.size(); ++i) {
      if (normalizeWorkspacePathKey(known_workspaces_[i].path) == k) return i;
    }
    return std::string::npos;
  };
  const size_t src_i = findIdx(src_key);
  const size_t dst_i = findIdx(target_key);
  if (src_i == std::string::npos || dst_i == std::string::npos || src_i == dst_i) return;

  auto moved = std::move(known_workspaces_[src_i]);
  known_workspaces_.erase(known_workspaces_.begin() + static_cast<std::ptrdiff_t>(src_i));
  size_t insert_pos = findIdx(target_key);
  if (insert_pos == std::string::npos) return;
  if (insert_after) ++insert_pos;
  known_workspaces_.insert(known_workspaces_.begin() + static_cast<std::ptrdiff_t>(insert_pos),
                           std::move(moved));

  workspace_snapshot_.workspace_ids.clear();
  for (const auto& rec : known_workspaces_) {
    if (!rec.id.empty()) workspace_snapshot_.workspace_ids.push_back(rec.id);
  }
  rebuildWorkspaceGroups(known_workspaces_);
  persistWorkspaceSnapshotAsync();
  notifyUiChanged();
}

void AppController::reorderSession(const std::string& scope_key,
                                   const std::string& src_id,
                                   const std::string& target_id,
                                   bool insert_after) {
  if (scope_key.empty() || src_id.empty() || target_id.empty() || src_id == target_id) return;
  const WorkspaceGroup* grp = nullptr;
  for (const auto& g : workspace_groups_) {
    if (g.key == scope_key) {
      grp = &g;
      break;
    }
  }
  if (!grp) return;

  bool src_pinned = false;
  bool dst_pinned = false;
  bool found_src = false;
  bool found_dst = false;
  std::vector<std::string> order;
  order.reserve(grp->session_indices.size());
  for (size_t idx : grp->session_indices) {
    const auto& r = sessions_[idx];
    order.push_back(r.id);
    if (r.id == src_id) {
      src_pinned = r.pinned;
      found_src = true;
    }
    if (r.id == target_id) {
      dst_pinned = r.pinned;
      found_dst = true;
    }
  }
  // 对齐原版：仅允许在同置顶分区（置顶区内或非置顶区内）拖拽排序
  if (!found_src || !found_dst || src_pinned != dst_pinned) return;

  order.erase(std::remove(order.begin(), order.end(), src_id), order.end());
  auto dit = std::find(order.begin(), order.end(), target_id);
  if (dit == order.end()) return;
  if (insert_after) ++dit;
  order.insert(dit, src_id);

  config_.manual_session_orders[scope_key] = std::move(order);
  session_order_mode_ = SessionOrderMode::Manual;
  config_.sidebar_order_by = "manual";
  rebuildWorkspaceGroups(known_workspaces_);
  persistConfigAsync();
  notifyUiChanged();
}

void AppController::pickAndAddWorkspaceFolder() {
  el::ui::FileDialogOptions opt;
  opt.mode = el::ui::FileDialogMode::OpenDirectory;
  opt.multiple = false;
  opt.title = L"添加工作区文件夹";
  opt.initialDir = active_workspace_w_;
  auto chosen = el::ui::showFileDialog(opt);
  if (!chosen.empty()) {
    addWorkspaceFolder(utf::wideToUtf8(chosen.front()));
  }
}

void AppController::switchActiveWorkspace(const std::string& path) {
  if (path.empty()) return;
  active_workspace_w_ = utf::utf8ToWide(path);
  resolveActiveWorld();
  refreshWorkspaceFiles();
  notifyUiChanged();
}

void AppController::attachSessionToWorkspace(const std::string& session_id, const std::string& cwd) {
  if (session_id.empty() || cwd.empty()) return;
  const std::string key = normalizeWorkspacePathKey(cwd);
  bool updated = false;
  const int64_t now_ms = nowEpochMs();
  for (auto& rec : known_workspaces_) {
    if (normalizeWorkspacePathKey(rec.path) != key) continue;
    auto& sids = rec.session_ids;
    if (std::find(sids.begin(), sids.end(), session_id) == sids.end()) {
      sids.insert(sids.begin(), session_id);
      rec.updated_at_ms = now_ms;
      rec.updated_at_iso = compat::formatIso8601Utc(now_ms);
      if (auto it = workspace_snapshot_.workspaces.find(rec.id); it != workspace_snapshot_.workspaces.end()) {
        it->second.session_ids = sids;
        it->second.updated_at_ms = rec.updated_at_ms;
        it->second.updated_at_iso = rec.updated_at_iso;
      }
      updated = true;
    }
    break;
  }
  if (updated) persistWorkspaceSnapshotAsync();
}

void AppController::addWorkspaceFolder(std::string path) {
  if (path.empty()) return;
  const std::string key = normalizeWorkspacePathKey(path);
  std::string ws_id;
  bool exists = false;
  for (const auto& rec : known_workspaces_) {
    if (normalizeWorkspacePathKey(rec.path) == key) {
      exists = true;
      ws_id = rec.id;
      break;
    }
  }
  if (!exists) {
    compat::WorkspaceRecord rec;
    rec.id = "ws-" + crypto::randomUuidV4().substr(0, 12);
    ws_id = rec.id;
    rec.path = path;
    rec.title = utf::wideToUtf8(formatWorkspaceDisplayLabel(path));
    if (rec.title.empty()) rec.title = path;
    rec.created_at_ms = nowEpochMs();
    rec.updated_at_ms = rec.created_at_ms;
    known_workspaces_.insert(known_workspaces_.begin(), rec);
    workspace_snapshot_.initialized = true;
    workspace_snapshot_.default_workspace_id = rec.id;
    workspace_snapshot_.workspace_ids.insert(workspace_snapshot_.workspace_ids.begin(), rec.id);
    workspace_snapshot_.workspaces[rec.id] = rec;
    persistWorkspaceSnapshotAsync();
  }
  rebuildWorkspaceGroups(known_workspaces_);
  for (auto& g : workspace_groups_) {
    if (g.key == key) {
      g.expanded = true;
      config_.workspace_expanded[key] = true;
    }
  }
  persistConfigAsync();
  notifyWorkspaceAddedInGroupIfPending(ws_id, path, key);
  createNewSessionInWorkspace(path);
  notifyUiChanged();
}

void AppController::toggleSessionUnread(const std::string& session_id) {
  for (auto& r : sessions_) {
    if (r.id == session_id) {
      r.unread = !r.unread;
      break;
    }
  }
  notifyUiChanged();
}

void AppController::copySessionId(const std::string& session_id) {
  if (session_id.empty()) return;
  copyTextWithToast(utf::utf8ToWide(session_id),
                    std::wstring(tr(L"已复制 Session ID", L"Session ID copied")));
}

void AppController::requestArchiveSession(const std::string& session_id) {
  if (session_id.empty()) return;
  if (isSessionRunningLive(session_id)) {
    std::wstring title = utf::utf8ToWide(session_id);
    for (const auto& r : sessions_) {
      if (r.id == session_id) {
        title = r.title;
        break;
      }
    }
    sidebar_action_modal_.kind = SidebarModalKind::ConfirmStopArchive;
    sidebar_action_modal_.target_id = session_id;
    sidebar_action_modal_.target_key.clear();
    sidebar_action_modal_.current_name = std::move(title);
    sidebar_action_modal_.detail = std::wstring(
        tr(L"该会话正在运行，归档前将先停止当前任务。",
           L"This session is currently running and will be stopped before archiving."));
    notifyUiChanged();
    return;
  }
  setSessionArchived(session_id, true);
}

void AppController::confirmStopAndArchiveSession() {
  const std::string sid = sidebar_action_modal_.target_id;
  sidebar_action_modal_ = {};
  if (sid.empty()) {
    notifyUiChanged();
    return;
  }
  stopSessionById(sid, "archived by user");
  for (auto& r : sessions_) {
    if (r.id == sid) {
      r.running_bg = false;
      r.running_subagents = 0;
      r.pending_interaction.clear();
      break;
    }
  }
  setSessionArchived(sid, true);
  // 停止运行中任务并归档时，将 Toast 主文案替换为原版「已停止并归档，可」
  if (sidebar_toast_.has_value() && sidebar_toast_->undo_archive_session_id == sid) {
    sidebar_toast_->message =
        std::wstring(tr(L"已停止并归档，可", L"Stopped and archived. "));
    notifyUiChanged();
  }
}

void AppController::undoArchiveSession(const std::string& session_id) {
  dismissSidebarToast();
  setSessionArchived(session_id, false);
}

void AppController::togglePinSession(const std::string& session_id) {
  bool now_pinned = false;
  for (auto& r : sessions_) {
    if (r.id == session_id) {
      r.pinned = !r.pinned;
      now_pinned = r.pinned;
      break;
    }
  }
  auto& pins = workspace_snapshot_.pinned_session_ids;
  pins.erase(std::remove(pins.begin(), pins.end(), session_id), pins.end());
  if (now_pinned) pins.push_back(session_id);

  std::stable_sort(sessions_.begin(), sessions_.end(), [](const SessionListRow& a, const SessionListRow& b) {
    if (a.pinned != b.pinned) return a.pinned > b.pinned;
    return a.modified_ms > b.modified_ms;
  });
  rebuildWorkspaceGroups(known_workspaces_);
  persistWorkspaceSnapshotAsync();
  notifyUiChanged();
}

void AppController::setSessionArchived(const std::string& session_id, bool archived, bool silent) {
  for (auto& r : sessions_) {
    if (r.id == session_id) {
      r.archived = archived;
      break;
    }
  }
  auto& arch = workspace_snapshot_.archived_session_ids;
  arch.erase(std::remove(arch.begin(), arch.end(), session_id), arch.end());
  if (archived) arch.push_back(session_id);
  if (archived) {
    // 归档会话时同步关闭右侧 Dock 中已打开的对应侧边/子会话页签（对齐原版 closeArchivedTab）
    if (dock_state_.closeSessionTab(session_id) && !dock_state_.isExpanded()) {
      dock_focused_ = false;
    }
    if (active_session_id_ == session_id && session_filter_mode_ == SessionFilterMode::Active) {
      createNewSession();
    }
  }
  rebuildWorkspaceGroups(known_workspaces_);
  persistWorkspaceSnapshotAsync();
  if (!silent) {
    if (archived) {
      showSidebarToast(std::wstring(tr(L"会话已归档，可", L"Session archived. ")),
                       ToastTone::Neutral, session_id, session_filter_mode_ == SessionFilterMode::Active);
    } else {
      showSidebarToast(std::wstring(tr(L"已取消归档", L"Session unarchived")), ToastTone::Neutral);
    }
    status_banner_ = archived ? std::wstring(tr(L"会话已归档", L"Session archived"))
                              : std::wstring(tr(L"会话已从归档恢复", L"Session unarchived"));
  }
  notifyUiChanged();
}

void AppController::syncScheduledItemsFromService() {
  scheduled_items_view_.clear();
  for (auto& s : sessions_) s.has_schedule = false;
  if (!schedule_service_) return;
  for (const auto& r : schedule_service_->list()) {
    ScheduledItemView v;
    v.id = r.id;
    v.session_id = r.session_id;
    v.title = utf::utf8ToWide(r.title);
    v.prompt = utf::utf8ToWide(r.prompt);
    v.interval_sec = r.interval_sec;
    v.runs_done = r.runs_done;
    v.next_run_ms = r.timing.scheduled_at_ms;
    v.recurring = r.recurring;
    v.paused = r.paused;
    v.finished = r.finished;
    v.rule_kind = agent::scheduleRuleKindName(r.timing.kind);
    v.target_kind = r.target.kind;
    v.time_zone = utf::utf8ToWide(r.timing.time_zone);
    if (r.timing.kind == agent::ScheduleRuleKind::Daily || r.timing.kind == agent::ScheduleRuleKind::Weekly) {
      v.rule_detail = utf::utf8ToWide(r.timing.local_time.substr(0, 8));
    } else if (r.timing.kind == agent::ScheduleRuleKind::Cron) {
      v.rule_detail = utf::utf8ToWide(r.timing.cron_expression);
    } else if (r.timing.kind == agent::ScheduleRuleKind::RRule) {
      v.rule_detail = utf::utf8ToWide(r.timing.rrule_text);
    }
    v.status = utf::utf8ToWide(r.status);
    v.delivery_history.reserve(r.delivery_history.size());
    for (const auto& dh : r.delivery_history) {
      v.delivery_history.push_back({utf::utf8ToWide(dh.scheduled_at),
                                    utf::utf8ToWide(dh.delivered_at),
                                    dh.target_session_id});
    }
    if (!r.finished && !r.paused) {
      for (auto& s : sessions_) {
        if (s.id == r.session_id ||
            std::find(r.involved_session_ids.begin(), r.involved_session_ids.end(), s.id) !=
                r.involved_session_ids.end()) {
          s.has_schedule = true;
        }
      }
    }
    scheduled_items_view_.push_back(std::move(v));
  }
}

void AppController::setCreateScheduleModalOpen(bool open) {
  create_schedule_modal_open_ = open;
  notifyUiChanged();
}

void AppController::addScheduledTask(std::string prompt, int delay_or_interval_sec, bool recurring, std::string title) {
  if (prompt.empty() || delay_or_interval_sec <= 0 || !schedule_service_) return;
  auto res = schedule_service_->create(active_session_id_, std::move(prompt), delay_or_interval_sec, recurring, std::move(title));
  if (!res) {
    status_banner_ = utf::utf8ToWide("创建定时任务失败: " + res.error().message);
  }
  syncScheduledItemsFromService();
  create_schedule_modal_open_ = false;
  notifyUiChanged();
}

std::wstring AppController::addScheduledTaskTyped(std::string title,
                                                  std::string prompt,
                                                  nlohmann::json timing_spec,
                                                  std::string target_mode) {
  if (prompt.empty()) {
    return std::wstring(tr(L"请输入到期执行的指令", L"Please enter an instruction to run"));
  }
  if (!schedule_service_) {
    return std::wstring(tr(L"定时任务服务未就绪", L"Schedule service is not ready"));
  }
  if (title.empty()) title = utf::truncateUtf8Safe(prompt, 42, "…");
  agent::ScheduleTargetSpec tgt;
  const std::string cwd_utf8 = utf::wideToUtf8(active_workspace_w_);
  if (target_mode == "new") {
    tgt.kind = "new";
    tgt.create_cwd = cwd_utf8;
    tgt.create_preset = active_session_preset_id_;
  } else if (target_mode == "new_once" || active_session_id_.empty()) {
    tgt.kind = "new_once";
    tgt.create_cwd = cwd_utf8;
    tgt.create_preset = active_session_preset_id_;
  } else {
    tgt.kind = "session";
    tgt.session_id = active_session_id_;
  }
  auto res = schedule_service_->createTyped(
      std::move(title), std::move(prompt), timing_spec, tgt, active_session_id_);
  if (!res) {
    const std::string& detail = res.error().message.empty() ? res.error().code : res.error().message;
    const std::wstring err = std::wstring(tr(L"创建定时任务失败：", L"Failed to create automation: ")) +
                             utf::utf8ToWide(detail);
    status_banner_ = err;
    notifyUiChanged();
    return err;
  }
  syncScheduledItemsFromService();
  create_schedule_modal_open_ = false;
  status_banner_ = std::wstring(tr(L"自动化任务已创建", L"Automation created"));
  notifyUiChanged();
  return {};
}

void AppController::runScheduledTaskNow(const std::string& task_id) {
  if (update_install_locked_ || task_id.empty() || !schedule_service_) return;
  auto self = shared_from_this();
  pool_.post([self, task_id]() {
    auto res = self->schedule_service_->runNow(task_id);
    self->postUi([self, ok = static_cast<bool>(res),
                  err = res ? std::string{} : res.error().message]() {
      self->syncScheduledItemsFromService();
      self->status_banner_ = ok ? std::wstring(self->tr(L"已触发自动化任务执行", L"Scheduled task triggered"))
                                : utf::utf8ToWide("触发失败: " + err);
    }, el::PostScope::Recompose);
  });
}

void AppController::togglePauseScheduledTask(const std::string& task_id) {
  if (!schedule_service_) return;
  if (auto cur = schedule_service_->view(task_id)) {
    agent::ScheduleService::EditPatch p;
    p.paused = !cur->paused;
    (void)schedule_service_->edit(task_id, p);
    syncScheduledItemsFromService();
  }
  notifyUiChanged();
}

void AppController::cancelScheduledTask(const std::string& task_id) {
  if (!schedule_service_) return;
  agent::ScheduleService::EditPatch p;
  p.remove = true;
  (void)schedule_service_->edit(task_id, p);
  syncScheduledItemsFromService();
  notifyUiChanged();
}

}  // namespace dsh::ui
