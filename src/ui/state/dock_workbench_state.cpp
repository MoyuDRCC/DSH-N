#include "ui/state/dock_workbench_state.h"

#include "base/utf.h"
#include "compat/paths.h"
#include "exec/ssh/ssh_config.h"
#include "ui/model/session_projector.h"
#include "ui/state/dock_file_ops.h"
#include "ui/theme/dsh_icons.h"

#include <algorithm>
#include <cstdlib>
#include <cwctype>

namespace dsh::ui {

namespace {

constexpr el::Color kFilesIconColor{0xFFF5A623u};
constexpr el::Color kTerminalIconColor{0xFF3B82F6u};
constexpr el::Color kBrowserIconColor{0xFF3B82F6u};

std::wstring shellTabTitle(std::wstring_view shell_kind, std::string_view ssh_host_id) {
  if (!ssh_host_id.empty()) {
    return L"ssh · " + utf::utf8ToWide(ssh_host_id);
  }
#if defined(_WIN32)
  if (shell_kind == L"cmd") return L"cmd.exe";
  if (shell_kind == L"pwsh") return L"pwsh";
  if (shell_kind == L"git-bash" || shell_kind == L"bash") return L"bash";
  if (shell_kind == L"wsl") return L"wsl";
  return L"powershell";
#else
  (void)shell_kind;
  return L"bash";
#endif
}

std::wstring extractLeafFileName(std::wstring_view key) {
  return extractFileLeafName(key);
}

}  // namespace

DockWorkbenchState::DockWorkbenchState()
    : current_surface_(createFreshSessionSurface()),
      dock_model_(current_surface_->model) {
  session_surfaces_[current_session_key_] = current_surface_;
#if !defined(_WIN32)
  preferred_shell_ = L"bash";
#endif
}

DockWorkbenchState::~DockWorkbenchState() {
  alive_token_.reset();
  closeAllTerminals();
}

std::wstring DockWorkbenchState::builtinTitle(std::wstring_view zh, std::wstring_view en) const {
  return std::wstring(english_ ? en : zh);
}

void DockWorkbenchState::syncBuiltinTitlesInModel(el::dock::DockModel& model) {
  std::vector<std::pair<el::dock::TabId, std::wstring>> updates;
  for (const auto& [raw_id, tab] : model.state().tabs) {
    if (tab.kind == L"guide") {
      updates.emplace_back(el::dock::TabId{raw_id}, builtinTitle(L"开始", L"Start"));
    } else if (tab.kind == L"files") {
      updates.emplace_back(el::dock::TabId{raw_id}, builtinTitle(L"文件", L"Files"));
    } else if (tab.kind == L"browser") {
      if (tab.title == L"浏览器" || tab.title == L"Browser") {
        updates.emplace_back(el::dock::TabId{raw_id}, builtinTitle(L"浏览器", L"Browser"));
      }
    } else if (tab.kind == L"turn_diff") {
      if (const auto* dr = findTurnDiffReview(tab.contentId)) {
        updates.emplace_back(
            el::dock::TabId{raw_id},
            english_ ? (L"Changes · Turn " + std::to_wstring(dr->turn))
                     : (L"变更审查 · 第 " + std::to_wstring(dr->turn) + L" 轮"));
      }
    } else if (tab.kind == L"compaction") {
      if (const auto* cp = findCompactionPreview(tab.contentId)) {
        updates.emplace_back(
            el::dock::TabId{raw_id},
            cp->manual ? builtinTitle(L"手动压缩上下文", L"Manual context compaction")
                       : builtinTitle(L"上下文已自动压缩", L"Automatic context compaction"));
      }
    }
  }
  for (const auto& [tid, title] : updates) {
    model.updateTabMeta(tid, title);
  }
}

void DockWorkbenchState::setEnglish(bool english) {
  if (english_ == english) return;
  english_ = english;
  for (auto& [_, b] : browsers_) {
    if (b.title == L"浏览器" || b.title == L"Browser") {
      b.title = builtinTitle(L"浏览器", L"Browser");
    }
  }
  if (dock_model_) syncBuiltinTitlesInModel(*dock_model_);
  for (auto& [_, surf] : session_surfaces_) {
    if (surf && surf->model && surf->model != dock_model_) {
      syncBuiltinTitlesInModel(*surf->model);
    }
  }
}

std::shared_ptr<el::dock::DockModel> DockWorkbenchState::createEmptySessionModel() {
  auto m = std::make_shared<el::dock::DockModel>();
  m->setMaxDockedPanes(2);
  return m;
}

std::shared_ptr<SessionDockSurface> DockWorkbenchState::createFreshSessionSurface() {
  auto surf = std::make_shared<SessionDockSurface>();
  surf->model = createEmptySessionModel();
  surf->expanded = false;
  surf->fullscreen = false;
  return surf;
}

size_t DockWorkbenchState::countDockedTabs(const el::dock::DockModel& model) const {
  size_t count = 0;
  for (const auto& pid : model.dockedPanesOrdered()) {
    if (const auto* pane = model.findPane(pid)) {
      count += pane->tabs.size();
    }
  }
  return count;
}

void DockWorkbenchState::ensureDockedPaneSeededIfExpanded(SessionDockSurface& surf) {
  if (!surf.expanded || !surf.model) return;
  if (countDockedTabs(*surf.model) == 0) {
    const std::wstring gid = L"guide-" + std::to_wstring(next_instance_id_++);
    auto tid = surf.model->openContent(L"guide", gid, builtinTitle(L"开始", L"Start"),
                                       L"compass", false, true);
    surf.model->activateTab(tid);
  }
}

void DockWorkbenchState::setExpanded(bool expanded) {
  if (!current_surface_) return;
  if (current_surface_->expanded == expanded) {
    if (expanded) ensureDockedPaneSeededIfExpanded(*current_surface_);
    return;
  }
  current_surface_->expanded = expanded;
  if (!expanded) {
    current_surface_->fullscreen = false;
  } else {
    ensureDockedPaneSeededIfExpanded(*current_surface_);
  }
  syncClosableStates();
  persistCurrentSessionLayout();
}

void DockWorkbenchState::setFullscreen(bool fullscreen) {
  if (!current_surface_) return;
  if (fullscreen && !current_surface_->expanded) {
    current_surface_->expanded = true;
    ensureDockedPaneSeededIfExpanded(*current_surface_);
  }
  if (current_surface_->fullscreen == fullscreen) return;
  current_surface_->fullscreen = fullscreen;
  syncClosableStates();
  persistCurrentSessionLayout();
}

void DockWorkbenchState::handleLayoutChanged() {
  if (!dock_model_) return;
  // 最后一个停靠页签被拖拽浮出或移空时，自动收起右侧栏并退出全屏（对齐原版 stores.ts）
  if (current_surface_ && current_surface_->expanded && countDockedTabs(*dock_model_) == 0) {
    current_surface_->expanded = false;
    current_surface_->fullscreen = false;
  }
  syncClosableStates();
  persistCurrentSessionLayout();
}

void DockWorkbenchState::triggerPaneFlash(el::dock::PaneId pane_id) {
  if (!pane_id.valid()) return;
  flash_pane_id_ = pane_id;
  ++flash_serial_;
}

bool DockWorkbenchState::isTabCurrentlyVisible(const el::dock::DockModel& model,
                                               el::dock::TabId tid) const {
  if (!tid.valid()) return false;
  const auto pid = model.ownerPaneOf(tid);
  const auto* pane = model.findPane(pid);
  if (!pane || pane->activeTab != tid) return false;
  if (pane->isFloat) return true;
  return isExpanded();
}

void DockWorkbenchState::flashIfAlreadyVisible(const el::dock::DockModel& model,
                                               el::dock::TabId tid) {
  if (isTabCurrentlyVisible(model, tid)) {
    triggerPaneFlash(model.ownerPaneOf(tid));
  }
}

bool DockWorkbenchState::isGuideCardPinned(std::wstring_view card_id) const {
  if (card_id == L"files") return true;
  return !unpinned_guide_cards_.contains(std::wstring(card_id));
}

void DockWorkbenchState::setGuideCardPinned(const std::wstring& card_id, bool pinned) {
  if (card_id == L"files") return;
  if (pinned) {
    unpinned_guide_cards_.erase(card_id);
  } else {
    unpinned_guide_cards_.insert(card_id);
  }
}

void DockWorkbenchState::initDefaultTabs() {
  if (!current_surface_) {
    current_surface_ = createFreshSessionSurface();
    dock_model_ = current_surface_->model;
    session_surfaces_[current_session_key_] = current_surface_;
  }
  if (dock_model_) {
    syncBuiltinTitlesInModel(*dock_model_);
    syncClosableStates();
  }
}

std::shared_ptr<SessionDockSurface> DockWorkbenchState::ensureSessionSurface(
    std::string_view session_id) {
  const std::string key = session_id.empty() ? "__draft__" : std::string(session_id);
  if (key == current_session_key_ && current_surface_) {
    return current_surface_;
  }
  if (auto it = session_surfaces_.find(key); it != session_surfaces_.end() && it->second) {
    return it->second;
  }
  auto created = createFreshSessionSurface();
  if (key != "__draft__") {
    (void)tryLoadSessionSurfaceFromDisk(key, *created);
  }
  session_surfaces_[key] = created;
  return created;
}

std::shared_ptr<el::dock::DockModel> DockWorkbenchState::ensureSessionModel(
    std::string_view session_id) {
  auto surf = ensureSessionSurface(session_id);
  return surf ? surf->model : nullptr;
}

void DockWorkbenchState::switchSession(const std::string& session_id) {
  const std::string key = session_id.empty() ? "__draft__" : session_id;
  if (key == current_session_key_ && current_surface_ && dock_model_) return;
  if (!current_session_key_.empty() && current_surface_) {
    persistCurrentSessionLayout();
    session_surfaces_[current_session_key_] = current_surface_;
  }
  current_session_key_ = key;
  auto it = session_surfaces_.find(key);
  if (it != session_surfaces_.end() && it->second) {
    current_surface_ = it->second;
  } else {
    current_surface_ = createFreshSessionSurface();
    if (key != "__draft__") {
      (void)tryLoadSessionSurfaceFromDisk(key, *current_surface_);
    }
    session_surfaces_[key] = current_surface_;
  }
  dock_model_ = current_surface_->model;
  if (dock_model_) {
    syncBuiltinTitlesInModel(*dock_model_);
    syncClosableStates();
  }
}

void DockWorkbenchState::bindDraftSession(const std::string& new_session_id) {
  if (new_session_id.empty()) return;
  auto draft_it = session_surfaces_.find("__draft__");
  std::shared_ptr<SessionDockSurface> draft_surf =
      (current_session_key_ == "__draft__")
          ? current_surface_
          : (draft_it != session_surfaces_.end() ? draft_it->second : nullptr);
  if (draft_surf && !session_surfaces_.contains(new_session_id)) {
    session_surfaces_.erase("__draft__");
    session_surfaces_[new_session_id] = draft_surf;
    for (auto& [_, b] : browsers_) {
      if (b.owner_session_id.empty() || b.owner_session_id == "__draft__") {
        b.owner_session_id = new_session_id;
      }
    }
    if (current_session_key_ == "__draft__") {
      current_session_key_ = new_session_id;
      current_surface_ = draft_surf;
      dock_model_ = draft_surf->model;
    }
    saveSessionSurfaceToDisk(new_session_id, *draft_surf);
    return;
  }
  if (current_session_key_ == "__draft__") {
    switchSession(new_session_id);
  }
}

void DockWorkbenchState::resetToNewDraftSession() {
  if (!current_session_key_.empty() && current_session_key_ != "__draft__" && current_surface_) {
    persistCurrentSessionLayout();
    session_surfaces_[current_session_key_] = current_surface_;
  }
  // 替换草稿会话前回收旧草稿独占的终端、浏览器与文件预览，避免孤儿实例泄漏
  std::vector<el::dock::DockTab> old_draft_tabs;
  if (auto it = session_surfaces_.find("__draft__");
      it != session_surfaces_.end() && it->second && it->second->model) {
    for (const auto& tid : it->second->model->allTabsOrdered()) {
      if (const auto* tab = it->second->model->findTab(tid)) old_draft_tabs.push_back(*tab);
    }
  }
  current_session_key_ = "__draft__";
  current_surface_ = createFreshSessionSurface();
  dock_model_ = current_surface_->model;
  session_surfaces_[current_session_key_] = current_surface_;
  for (const auto& tab : old_draft_tabs) {
    handleTabClosed(tab);
  }
  syncClosableStates();
}

void DockWorkbenchState::closeTerminalHandles(TerminalTabState& st) {
  ++st.spawn_gen;
  if (st.pty) {
    st.pty->close();
    st.pty.reset();
  }
  if (st.remote_pty) {
    st.remote_pty->close();
    st.remote_pty.reset();
  }
}

void DockWorkbenchState::closeAllTerminals() {
  for (auto& [_, term] : terminals_) {
    if (term) {
      closeTerminalHandles(*term);
    }
  }
  terminals_.clear();
}

void DockWorkbenchState::setPreferredShell(std::wstring shell_kind) {
  if (shell_kind.starts_with(L"ssh:")) return;
#if defined(_WIN32)
  preferred_shell_ = shell_kind.empty() ? L"powershell" : std::move(shell_kind);
#else
  preferred_shell_ = shell_kind.empty() ? L"bash" : std::move(shell_kind);
#endif
}

const OpenFileTab* DockWorkbenchState::findOpenFile(std::wstring_view content_id) const {
  auto it = open_files_.find(std::wstring(content_id));
  return it == open_files_.end() ? nullptr : &it->second;
}

OpenFileTab* DockWorkbenchState::findOpenFileMut(std::wstring_view content_id) {
  auto it = open_files_.find(std::wstring(content_id));
  return it == open_files_.end() ? nullptr : &it->second;
}

TerminalTabState* DockWorkbenchState::findTerminal(std::wstring_view content_id) {
  auto it = terminals_.find(std::wstring(content_id));
  return it == terminals_.end() ? nullptr : it->second.get();
}

const TerminalTabState* DockWorkbenchState::findTerminal(std::wstring_view content_id) const {
  auto it = terminals_.find(std::wstring(content_id));
  return it == terminals_.end() ? nullptr : it->second.get();
}

BrowserTabState* DockWorkbenchState::findBrowser(std::wstring_view content_id) {
  auto it = browsers_.find(std::wstring(content_id));
  return it == browsers_.end() ? nullptr : &it->second;
}

const BrowserTabState* DockWorkbenchState::findBrowser(std::wstring_view content_id) const {
  auto it = browsers_.find(std::wstring(content_id));
  return it == browsers_.end() ? nullptr : &it->second;
}

const CompactionPreviewTab* DockWorkbenchState::findCompactionPreview(std::wstring_view content_id) const {
  auto it = compaction_tabs_.find(std::wstring(content_id));
  return it == compaction_tabs_.end() ? nullptr : &it->second;
}

const TurnDiffReviewTab* DockWorkbenchState::findTurnDiffReview(std::wstring_view content_id) const {
  auto it = diff_review_tabs_.find(std::wstring(content_id));
  return it == diff_review_tabs_.end() ? nullptr : &it->second;
}

TurnDiffReviewTab* DockWorkbenchState::findTurnDiffReviewMut(std::wstring_view content_id) {
  auto it = diff_review_tabs_.find(std::wstring(content_id));
  return it == diff_review_tabs_.end() ? nullptr : &it->second;
}

el::dock::PaneId DockWorkbenchState::resolveEffectivePaneId(el::dock::PaneId pane_id) const {
  if (pane_id.valid()) return pane_id;
  if (dock_model_ && dock_model_->state().focusedPane.valid()) {
    return dock_model_->state().focusedPane;
  }
  return {};
}

PaneNavigatorState& DockWorkbenchState::paneNavigator(el::dock::PaneId pane_id) {
  if (!current_surface_) return fallback_nav_;
  const auto eff = resolveEffectivePaneId(pane_id);
  return current_surface_->pane_nav[eff.v];
}

const PaneNavigatorState& DockWorkbenchState::paneNavigator(el::dock::PaneId pane_id) const {
  if (!current_surface_) return fallback_nav_;
  const auto eff = resolveEffectivePaneId(pane_id);
  auto it = current_surface_->pane_nav.find(eff.v);
  return it == current_surface_->pane_nav.end() ? fallback_nav_ : it->second;
}

bool DockWorkbenchState::paneNavigatorOpen(el::dock::PaneId pane_id) const {
  return paneNavigator(pane_id).open;
}

void DockWorkbenchState::setPaneNavigatorOpen(el::dock::PaneId pane_id, bool open) {
  auto& nav = paneNavigator(pane_id);
  if (nav.open == open) return;
  nav.open = open;
  persistCurrentSessionLayout();
}

float DockWorkbenchState::paneNavigatorWidth(el::dock::PaneId pane_id) const {
  return paneNavigator(pane_id).width;
}

void DockWorkbenchState::setPaneNavigatorWidth(el::dock::PaneId pane_id, float width) {
  auto& nav = paneNavigator(pane_id);
  nav.width = std::clamp(width, 180.f, 520.f);
}

bool DockWorkbenchState::isFilesSearchOpen(el::dock::PaneId pane_id) const {
  return paneNavigator(pane_id).search_bar_open;
}

void DockWorkbenchState::setFilesSearchOpen(el::dock::PaneId pane_id, bool open) {
  auto& nav = paneNavigator(pane_id);
  nav.search_bar_open = open;
  if (!open && !nav.search_query.empty()) {
    nav.search_query.clear();
  }
}

void DockWorkbenchState::toggleFilesSearch(el::dock::PaneId pane_id) {
  setFilesSearchOpen(pane_id, !isFilesSearchOpen(pane_id));
}

const std::wstring& DockWorkbenchState::fileTreeFilter(el::dock::PaneId pane_id) const {
  return paneNavigator(pane_id).search_query;
}

void DockWorkbenchState::setFileTreeFilter(el::dock::PaneId pane_id, std::wstring text) {
  paneNavigator(pane_id).search_query = std::move(text);
}

void DockWorkbenchState::toggleShowHiddenFiles() {
  show_hidden_files_ = !show_hidden_files_;
  rebuildFileTreeRows();
}

void DockWorkbenchState::setRespectGitignore(bool respect) {
  if (respect_gitignore_ == respect) return;
  respect_gitignore_ = respect;
  rebuildFileTreeRows();
}

void DockWorkbenchState::addExclusionRule(std::wstring pattern) {
  size_t b = 0;
  size_t e = pattern.size();
  while (b < e && std::iswspace(pattern[b])) ++b;
  while (e > b && std::iswspace(pattern[e - 1])) --e;
  if (b >= e) return;
  std::wstring trimmed = pattern.substr(b, e - b);
  for (const auto& r : exclusion_rules_) {
    if (r.pattern == trimmed) return;
  }
  exclusion_rules_.push_back({std::move(trimmed), true});
  rebuildFileTreeRows();
}

void DockWorkbenchState::toggleExclusionRule(size_t index) {
  if (index >= exclusion_rules_.size()) return;
  exclusion_rules_[index].enabled = !exclusion_rules_[index].enabled;
  rebuildFileTreeRows();
}

void DockWorkbenchState::removeExclusionRule(size_t index) {
  if (index >= exclusion_rules_.size()) return;
  exclusion_rules_.erase(exclusion_rules_.begin() + static_cast<ptrdiff_t>(index));
  rebuildFileTreeRows();
}

void DockWorkbenchState::toggleDirExpanded(const std::wstring& rel_dir) {
  expanded_dirs_[rel_dir] = !expanded_dirs_[rel_dir];
  rebuildFileTreeRows();
}

void DockWorkbenchState::setDefaultExpandedDir(const std::wstring& rel_dir, bool expanded) {
  expanded_dirs_[rel_dir] = expanded;
}

void DockWorkbenchState::rebuildFileTreeRows() {
  file_tree_rows_ = buildVisibleFileTreeRows(L"");
}

void DockWorkbenchState::rebuildWorkspaceLookupIndex() {
  ws_exact_index_.clear();
  ws_basename_index_.clear();
  ws_exact_index_.reserve(workspace_files_w_.size());
  ws_basename_index_.reserve(workspace_files_w_.size());
  for (const auto& rel : workspace_files_w_) {
    const std::wstring norm_rel = normalizeFileLookupKey(rel);
    if (!norm_rel.empty()) {
      ws_exact_index_.emplace(norm_rel, rel);
    }
    const std::wstring leaf = extractFileLeafName(rel);
    if (hasFileExtension(leaf)) {
      const std::wstring norm_leaf = normalizeFileLookupKey(leaf);
      auto [it, inserted] = ws_basename_index_.emplace(norm_leaf, rel);
      // 同名文件出现多个时清空值标记歧义，避免误跳转
      if (!inserted && it->second != rel) {
        it->second.clear();
      }
    }
  }
}

std::wstring DockWorkbenchState::resolveWorkspaceFileMention(std::wstring_view token) const {
  if (token.empty() || ws_exact_index_.empty()) return {};
  const std::wstring norm = normalizeFileLookupKey(token);
  if (norm.empty()) return {};
  if (auto it = ws_exact_index_.find(norm); it != ws_exact_index_.end()) {
    return it->second;
  }
  if (norm.find(L'/') == std::wstring::npos && hasFileExtension(norm)) {
    if (auto it = ws_basename_index_.find(norm); it != ws_basename_index_.end() && !it->second.empty()) {
      return it->second;
    }
  }
  return {};
}

void DockWorkbenchState::revealWorkspaceDirInFilesTab(std::wstring_view rel_dir) {
  std::wstring norm(rel_dir);
  for (wchar_t& c : norm) {
    if (c == L'\\') c = L'/';
  }
  while (norm.starts_with(L"./")) norm.erase(0, 2);
  while (!norm.empty() && norm.front() == L'/') norm.erase(0, 1);
  while (!norm.empty() && norm.back() == L'/') norm.pop_back();
  if (!norm.empty() && norm != L".") {
    size_t pos = 0;
    while (pos < norm.size()) {
      const size_t slash = norm.find(L'/', pos);
      const std::wstring seg = (slash == std::wstring::npos) ? norm : norm.substr(0, slash);
      if (!seg.empty()) expanded_dirs_[seg] = true;
      if (slash == std::wstring::npos) break;
      pos = slash + 1;
    }
    rebuildFileTreeRows();
  }
  openFilesTab();
}

bool DockWorkbenchState::canAddTabInPane(el::dock::PaneId pane_id) const {
  if (!dock_model_) return false;
  const el::dock::DockPane* pane = dock_model_->findPane(pane_id);
  if (!pane) return false;
  for (el::dock::TabId tid : pane->tabs) {
    if (const el::dock::DockTab* t = dock_model_->findTab(tid); t && t->kind == L"guide") {
      return false;
    }
  }
  return true;
}

el::dock::TabId DockWorkbenchState::findActiveGuideInPane(el::dock::PaneId pane_id) const {
  if (!dock_model_) return {};
  const el::dock::PaneId pid = pane_id.valid() ? pane_id : dock_model_->state().focusedPane;
  const el::dock::DockPane* pane = dock_model_->findPane(pid);
  if (!pane || !pane->activeTab.valid()) return {};
  if (const el::dock::DockTab* t = dock_model_->findTab(pane->activeTab); t && t->kind == L"guide") {
    return t->id;
  }
  return {};
}

el::dock::TabId DockWorkbenchState::openGuideInPane(el::dock::PaneId pane_id) {
  if (!dock_model_) return {};
  const el::dock::PaneId target = pane_id.valid() ? pane_id : dock_model_->state().focusedPane;
  if (const el::dock::DockPane* pane = dock_model_->findPane(target)) {
    for (el::dock::TabId tid : pane->tabs) {
      if (const el::dock::DockTab* t = dock_model_->findTab(tid); t && t->kind == L"guide") {
        flashIfAlreadyVisible(*dock_model_, tid);
        dock_model_->activateTab(tid);
        return tid;
      }
    }
  }
  const std::wstring gid = L"guide-" + std::to_wstring(next_instance_id_++);
  auto tid = dock_model_->openContent(L"guide", gid, builtinTitle(L"开始", L"Start"),
                                      L"compass", true, true, target);
  syncClosableStates();
  persistCurrentSessionLayout();
  return tid;
}

el::dock::TabId DockWorkbenchState::openFilesTab(el::dock::PaneId preferred_pane,
                                                 el::dock::TabId replace_tab) {
  if (!dock_model_) return {};
  if (auto existing = dock_model_->findContentTab(L"files", L"workspace-files"); existing.valid()) {
    flashIfAlreadyVisible(*dock_model_, existing);
    dock_model_->activateTab(existing);
    // 若在引导页中点击了已存在的文件页，揭示已有标签并关闭该引导页（对齐原版 GuideView）
    if (replace_tab.valid() && replace_tab != existing) {
      if (const auto* rt = dock_model_->findTab(replace_tab); rt && rt->kind == L"guide") {
        const auto snap = *rt;
        if (dock_model_->closeTab(snap.id)) {
          handleTabClosed(snap);
        }
      }
    }
    syncClosableStates();
    return existing;
  }
  if (!replace_tab.valid()) replace_tab = findActiveGuideInPane(preferred_pane);
  const std::wstring title = builtinTitle(L"文件", L"Files");
  el::dock::TabId tid;
  if (replace_tab.valid()) {
    tid = dock_model_->replaceTab(replace_tab, L"files", L"workspace-files", title, L"folder",
                                  kFilesIconColor, true, true);
  } else {
    tid = dock_model_->openContent(L"files", L"workspace-files", title, L"folder", true, true,
                                   preferred_pane, true, kFilesIconColor);
  }
  syncClosableStates();
  persistCurrentSessionLayout();
  return tid;
}

el::dock::TabId DockWorkbenchState::openTerminalTab(const std::wstring& working_dir,
                                                    PostUiFn post_ui,
                                                    std::wstring shell_kind,
                                                    el::dock::PaneId preferred_pane,
                                                    el::dock::TabId replace_tab) {
  if (!dock_model_) return {};
  const std::string wd_utf8 = utf::wideToUtf8(working_dir);
  const auto ws_ssh = exec::ssh::parseSshWorkspaceUri(wd_utf8);

  std::string ssh_host_id;
  std::string ssh_remote_dir;
  std::wstring chosen_shell = shell_kind;
  if (chosen_shell.starts_with(L"ssh:")) {
    ssh_host_id = utf::wideToUtf8(chosen_shell.substr(4));
    if (ws_ssh && ws_ssh->host_id == ssh_host_id) {
      ssh_remote_dir = ws_ssh->remote_path;
    }
  } else if (ws_ssh && chosen_shell.empty()) {
    ssh_host_id = ws_ssh->host_id;
    ssh_remote_dir = ws_ssh->remote_path;
    chosen_shell = L"ssh:" + utf::utf8ToWide(ssh_host_id);
  } else if (chosen_shell.empty()) {
    chosen_shell = preferred_shell_;
  }

  const std::wstring cid = L"term-" + std::to_wstring(next_instance_id_++);
  auto st = std::make_unique<TerminalTabState>();
  st->content_id = cid;
  st->shell_kind = chosen_shell;
  st->working_dir = ws_ssh ? std::wstring{} : working_dir;
  st->ssh_host_id = ssh_host_id;
  st->ssh_remote_dir = ssh_remote_dir;
  st->model = std::make_shared<el::terminal::TerminalModel>();
  TerminalTabState* raw = st.get();
  terminals_[cid] = std::move(st);

  if (!replace_tab.valid()) replace_tab = findActiveGuideInPane(preferred_pane);
  const std::wstring title = shellTabTitle(chosen_shell, ssh_host_id);
  el::dock::TabId tid;
  if (replace_tab.valid()) {
    tid = dock_model_->replaceTab(replace_tab, L"terminal", cid, title, L"terminal",
                                  kTerminalIconColor, true, true);
  } else {
    tid = dock_model_->openContent(L"terminal", cid, title, L"terminal", true, true,
                                   preferred_pane, true, kTerminalIconColor);
  }
  syncClosableStates();
  persistCurrentSessionLayout();
  spawnPtyForTerminal(*raw, std::move(post_ui));
  return tid;
}

el::dock::TabId DockWorkbenchState::splitPaneWithGuide(el::dock::PaneId target_pane) {
  if (!dock_model_ || !dock_model_->canSplitMore()) return {};
  const std::wstring gid = L"guide-" + std::to_wstring(next_instance_id_++);
  auto tid = dock_model_->splitPaneWithNewTab(target_pane, el::Orientation::Horizontal,
                                              L"guide", gid, builtinTitle(L"开始", L"Start"), L"compass",
                                              el::Color(0u), true, true, true);
  syncClosableStates();
  persistCurrentSessionLayout();
  return tid;
}

bool DockWorkbenchState::isContentReferencedInAnySession(std::wstring_view kind,
                                                         std::wstring_view content_id) const {
  auto modelHas = [&](const std::shared_ptr<el::dock::DockModel>& m) {
    return m && m->findContentTab(kind, content_id).valid();
  };
  if (modelHas(dock_model_)) return true;
  for (const auto& [_, surf] : session_surfaces_) {
    if (surf && surf->model && surf->model != dock_model_ && modelHas(surf->model)) return true;
  }
  return false;
}

void DockWorkbenchState::handleTabClosed(const el::dock::DockTab& tab) {
  if (!isContentReferencedInAnySession(tab.kind, tab.contentId)) {
    if (tab.kind == L"terminal") {
      if (auto it = terminals_.find(tab.contentId); it != terminals_.end()) {
        if (it->second) closeTerminalHandles(*it->second);
        terminals_.erase(it);
      }
    } else if (tab.kind == L"browser") {
      if (auto it = browsers_.find(tab.contentId); it != browsers_.end()) {
        if (it->second.controller) it->second.controller->destroyHost();
        browsers_.erase(it);
      }
    } else if (tab.kind == L"file") {
      if (auto it = open_files_.find(tab.contentId); it != open_files_.end()) {
        if (it->second.webview_ctrl) it->second.webview_ctrl->destroyHost();
        open_files_.erase(it);
      }
    } else if (tab.kind == L"compaction") {
      compaction_tabs_.erase(tab.contentId);
    } else if (tab.kind == L"turn_diff") {
      diff_review_tabs_.erase(tab.contentId);
    }
  }

  // 停靠区最后一个标签被关闭时自动收起右侧栏并退出全屏（不再强制回填引导页，对齐原版）
  if (dock_model_ && current_surface_ && countDockedTabs(*dock_model_) == 0) {
    current_surface_->expanded = false;
    current_surface_->fullscreen = false;
  }
  syncClosableStates();
  persistCurrentSessionLayout();
}

bool DockWorkbenchState::closeSessionTab(std::string_view session_id) {
  if (!dock_model_ || session_id.empty()) return false;
  const std::wstring cid = utf::utf8ToWide(session_id);
  bool closed_any = false;
  // 归档或清理会话时，同步关闭停靠及悬浮面板中所有匹配该会话 ID 的页签
  for (auto tid = dock_model_->findContentTab(L"session", cid); tid.valid();
       tid = dock_model_->findContentTab(L"session", cid)) {
    const el::dock::DockTab* t = dock_model_->findTab(tid);
    if (!t) break;
    const el::dock::DockTab snap = *t;
    if (!dock_model_->closeTab(snap.id)) break;
    handleTabClosed(snap);
    closed_any = true;
  }
  return closed_any;
}

bool DockWorkbenchState::closeActiveTab() {
  if (!dock_model_) return false;
  const el::dock::DockPane* pane = dock_model_->findPane(dock_model_->state().focusedPane);
  if (!pane || !pane->activeTab.valid()) return false;
  const el::dock::DockTab* tab = dock_model_->findTab(pane->activeTab);
  if (!tab) return false;
  // 唯一停靠引导页无法关闭，按 Ctrl+W 直接收起整个右侧面板（对齐原版快捷键语义）
  if (!tab->closable) {
    if (!pane->isFloat && tab->kind == L"guide" && isExpanded()) {
      setExpanded(false);
      return true;
    }
    return false;
  }
  const el::dock::DockTab snap = *tab;
  if (!dock_model_->closeTab(snap.id)) return false;
  handleTabClosed(snap);
  return true;
}

void DockWorkbenchState::syncClosableStates() {
  if (!dock_model_) return;
  const size_t docked_count = countDockedTabs(*dock_model_);
  el::dock::TabId sole_docked_guide{};
  if (docked_count == 1) {
    for (const auto& pid : dock_model_->dockedPanesOrdered()) {
      if (const auto* pane = dock_model_->findPane(pid); pane && pane->tabs.size() == 1) {
        if (const auto* t = dock_model_->findTab(pane->tabs.front()); t && t->kind == L"guide") {
          sole_docked_guide = t->id;
        }
      }
    }
  }
  std::vector<el::dock::TabId> ids;
  ids.reserve(dock_model_->state().tabs.size());
  for (const auto& [tid, _] : dock_model_->state().tabs) ids.push_back(el::dock::TabId{tid});
  for (el::dock::TabId tid : ids) {
    dock_model_->setTabClosable(tid, tid != sole_docked_guide);
  }
}

void DockWorkbenchState::activateLoadedFileTab(const std::wstring& key,
                                               const std::wstring& title,
                                               std::optional<OpenFileTab> fresh_tab,
                                               size_t flash_line,
                                               el::dock::PaneId preferred_pane,
                                               el::dock::TabId replace_tab) {
  auto existing = open_files_.find(key);
  if (existing == open_files_.end() && fresh_tab.has_value()) {
    if (!fresh_tab->controller) fresh_tab->controller = el::ui::CodeEditorController::create();
    if (fresh_tab->preview_kind == FilePreviewKind::Html && !fresh_tab->webview_ctrl) {
      fresh_tab->webview_ctrl = el::ui::WebViewController::create();
    }
    existing = open_files_.emplace(key, std::move(*fresh_tab)).first;
  }
  if (existing == open_files_.end() || !dock_model_) return;

  OpenFileTab& tab = existing->second;
  const std::wstring_view icon_name = guessFileIconName(key);
  const el::Color icon_color = guessFileIconColor(key);

  if (auto open_tid = dock_model_->findContentTab(L"file", key); open_tid.valid()) {
    flashIfAlreadyVisible(*dock_model_, open_tid);
    dock_model_->activateTab(open_tid);
  } else {
    if (!replace_tab.valid()) replace_tab = findActiveGuideInPane(preferred_pane);
    std::optional<el::dock::DockTab> replaced_snap;
    if (replace_tab.valid()) {
      if (const auto* old_t = dock_model_->findTab(replace_tab)) replaced_snap = *old_t;
      auto tid = dock_model_->replaceTab(replace_tab, L"file", key, title, icon_name,
                                         icon_color, true, true);
      dock_model_->activateTab(tid);
      if (replaced_snap && replaced_snap->kind == L"file" && replaced_snap->contentId != key) {
        handleTabClosed(*replaced_snap);
      }
    } else {
      auto tid = dock_model_->openContent(L"file", key, title, icon_name, true, true,
                                          preferred_pane, true, icon_color);
      dock_model_->activateTab(tid);
    }
  }
  syncClosableStates();
  persistCurrentSessionLayout();

  if (flash_line > 0) {
    tab.preview_mode = false;
    if (tab.controller) tab.controller->flashLine(flash_line);
  }
}

void DockWorkbenchState::toggleOpenFilePreviewMode(std::wstring_view content_id) {
  if (auto* ft = findOpenFileMut(content_id)) {
    if (ft->preview_kind == FilePreviewKind::Html ||
        ft->preview_kind == FilePreviewKind::Markdown ||
        (ft->preview_kind == FilePreviewKind::Spreadsheet && !ft->binary_spreadsheet)) {
      ft->preview_mode = !ft->preview_mode;
    }
  }
}

void DockWorkbenchState::setOpenFilePreviewMode(std::wstring_view content_id, bool preview_mode) {
  if (auto* ft = findOpenFileMut(content_id)) {
    if (ft->preview_kind == FilePreviewKind::Html ||
        ft->preview_kind == FilePreviewKind::Markdown ||
        (ft->preview_kind == FilePreviewKind::Spreadsheet && !ft->binary_spreadsheet)) {
      ft->preview_mode = preview_mode;
    }
  }
}

void DockWorkbenchState::toggleOpenFileWordWrap(std::wstring_view content_id) {
  if (auto* ft = findOpenFileMut(content_id)) {
    ft->word_wrap = !ft->word_wrap;
  }
}

bool DockWorkbenchState::updateOpenFileContent(std::wstring_view content_id, std::wstring new_content) {
  auto it = open_files_.find(std::wstring(content_id));
  if (it == open_files_.end() || it->second.isReadOnly()) return false;
  it->second.content = std::move(new_content);
  if (!it->second.dirty) {
    it->second.dirty = true;
    return true;
  }
  return false;
}

el::dock::TabId DockWorkbenchState::openPluginTab(std::wstring_view kind,
                                                  std::wstring_view title,
                                                  el::dock::PaneId preferred_pane,
                                                  el::dock::TabId replace_tab) {
  if (!dock_model_ || kind.empty()) return {};
  const std::wstring k(kind);
  const std::wstring lbl = title.empty() ? k : std::wstring(title);
  if (auto existing = dock_model_->findContentTab(k, k); existing.valid()) {
    flashIfAlreadyVisible(*dock_model_, existing);
    dock_model_->activateTab(existing);
    if (replace_tab.valid() && replace_tab != existing) {
      if (const auto* rt = dock_model_->findTab(replace_tab); rt && rt->kind == L"guide") {
        dock_model_->closeTab(replace_tab);
      }
    }
    syncClosableStates();
    persistCurrentSessionLayout();
    return existing;
  }
  if (!replace_tab.valid()) replace_tab = findActiveGuideInPane(preferred_pane);
  // 为内置及外部插件页签选择已注册的 elcpp 矢量图标名，避免未知名称回退成黑块
  std::wstring_view icon_name = L"package";
  if (k == L"timeline") icon_name = L"list";
  else if (k == L"forge") icon_name = L"git-pull-request";
  else if (k == L"worktree") icon_name = L"git-branch";
  else if (k == L"agent_terminals") icon_name = L"terminal";
  else if (k == L"inspector") icon_name = L"activity";
  el::dock::TabId tid = replace_tab.valid()
                            ? dock_model_->replaceTab(replace_tab, k, k, lbl, icon_name, {}, true, false)
                            : dock_model_->openContent(k, k, lbl, icon_name, true, false, preferred_pane, true);
  dock_model_->activateTab(tid);
  syncClosableStates();
  persistCurrentSessionLayout();
  return tid;
}

el::dock::TabId DockWorkbenchState::openForgeReviewTab(std::wstring_view pr_url,
                                                       std::wstring title,
                                                       el::dock::PaneId preferred_pane) {
  if (!dock_model_ || pr_url.empty()) return {};
  const std::wstring cid = pr_url.starts_with(L"url:") ? std::wstring(pr_url) : (L"url:" + std::wstring(pr_url));
  std::wstring lbl = std::move(title);
  if (lbl.empty()) {
    const std::wstring_view raw = std::wstring_view(cid).substr(4);
    const size_t slash = raw.find_last_of(L'/');
    lbl = (slash != std::wstring_view::npos && slash + 1 < raw.size())
              ? (L"PR #" + std::wstring(raw.substr(slash + 1)))
              : builtinTitle(L"PR 评审", L"PR Review");
  }
  if (auto existing = dock_model_->findContentTab(L"forge-review", cid); existing.valid()) {
    flashIfAlreadyVisible(*dock_model_, existing);
    dock_model_->activateTab(existing);
    return existing;
  }
  const auto replace_tab = findActiveGuideInPane(preferred_pane);
  el::dock::TabId tid =
      replace_tab.valid()
          ? dock_model_->replaceTab(replace_tab, L"forge-review", cid, lbl, L"git-pull-request", {}, true, true)
          : dock_model_->openContent(L"forge-review", cid, lbl, L"git-pull-request", true, true, preferred_pane, true);
  dock_model_->activateTab(tid);
  syncClosableStates();
  persistCurrentSessionLayout();
  return tid;
}

el::dock::TabId DockWorkbenchState::openSessionTab(std::string_view session_id,
                                                   std::wstring title,
                                                   el::dock::PaneId preferred_pane) {
  if (!dock_model_ || session_id.empty()) return {};
  const std::wstring cid = utf::utf8ToWide(session_id);
  const std::wstring lbl = title.empty() ? cid : std::move(title);
  if (auto existing = dock_model_->findContentTab(L"session", cid); existing.valid()) {
    flashIfAlreadyVisible(*dock_model_, existing);
    dock_model_->activateTab(existing);
    return existing;
  }
  const auto replace_tab = findActiveGuideInPane(preferred_pane);
  el::dock::TabId tid =
      replace_tab.valid()
          ? dock_model_->replaceTab(replace_tab, L"session", cid, lbl, L"message-square",
                                    kBrowserIconColor, true, true)
          : dock_model_->openContent(L"session", cid, lbl, L"message-square", true, true,
                                     preferred_pane, true, kBrowserIconColor);
  dock_model_->activateTab(tid);
  syncClosableStates();
  persistCurrentSessionLayout();
  return tid;
}

el::dock::TabId DockWorkbenchState::openScheduleTaskTab(std::string_view task_id,
                                                        std::wstring title,
                                                        el::dock::PaneId preferred_pane) {
  if (!dock_model_ || task_id.empty()) return {};
  const std::wstring cid = utf::utf8ToWide(task_id);
  const std::wstring lbl = title.empty() ? builtinTitle(L"自动化任务", L"Automation") : std::move(title);
  if (auto existing = dock_model_->findContentTab(L"schedule-task", cid); existing.valid()) {
    dock_model_->updateTabMeta(existing, lbl);
    flashIfAlreadyVisible(*dock_model_, existing);
    dock_model_->activateTab(existing);
    return existing;
  }
  const auto replace_tab = findActiveGuideInPane(preferred_pane);
  el::dock::TabId tid =
      replace_tab.valid()
          ? dock_model_->replaceTab(replace_tab, L"schedule-task", cid, lbl, L"clock", {}, true, true)
          : dock_model_->openContent(L"schedule-task", cid, lbl, L"clock", true, true, preferred_pane, true);
  dock_model_->activateTab(tid);
  syncClosableStates();
  persistCurrentSessionLayout();
  return tid;
}

bool DockWorkbenchState::closeScheduleTaskTab(std::string_view task_id) {
  if (task_id.empty()) return false;
  const std::wstring cid = utf::utf8ToWide(task_id);
  bool closed_any = false;
  for (auto& [sid_key, surf] : session_surfaces_) {
    if (!surf || !surf->model) continue;
    for (auto tid = surf->model->findContentTab(L"schedule-task", cid); tid.valid();
         tid = surf->model->findContentTab(L"schedule-task", cid)) {
      const el::dock::DockTab* t = surf->model->findTab(tid);
      if (!t) break;
      const el::dock::DockTab snap = *t;
      if (!surf->model->closeTab(snap.id)) break;
      if (surf == current_surface_) {
        handleTabClosed(snap);
      } else {
        if (countDockedTabs(*surf->model) == 0) {
          surf->expanded = false;
          surf->fullscreen = false;
        }
        saveSessionSurfaceToDisk(sid_key, *surf);
      }
      closed_any = true;
    }
  }
  return closed_any;
}

void DockWorkbenchState::updateScheduleTaskTabTitle(std::string_view task_id, std::wstring title) {
  if (task_id.empty() || title.empty()) return;
  const std::wstring cid = utf::utf8ToWide(task_id);
  for (auto& [_, surf] : session_surfaces_) {
    if (!surf || !surf->model) continue;
    if (auto tid = surf->model->findContentTab(L"schedule-task", cid); tid.valid()) {
      surf->model->updateTabMeta(tid, title);
    }
  }
}

bool DockWorkbenchState::floatActiveTab() {
  if (!dock_model_) return false;
  const auto* pane = dock_model_->findPane(dock_model_->state().focusedPane);
  if (!pane || !pane->activeTab.valid()) return false;
  const el::Rect rect{220.f, 96.f, 760.f, 560.f};
  const bool ok = dock_model_->floatTab(pane->activeTab, rect);
  if (ok) {
    syncClosableStates();
    persistCurrentSessionLayout();
  }
  return ok;
}

el::dock::TabId DockWorkbenchState::openCompactionPreviewTab(CompactionPreviewTab data,
                                                             el::dock::PaneId preferred_pane) {
  if (!dock_model_) return {};
  if (data.tab_key.empty()) data.tab_key = L"compact-" + std::to_wstring(next_instance_id_++);
  const std::wstring cid = data.tab_key;
  const std::wstring title = data.title.empty() ? builtinTitle(L"压缩摘要", L"Compaction") : data.title;
  compaction_tabs_[cid] = std::move(data);
  if (auto existing = dock_model_->findContentTab(L"compaction", cid); existing.valid()) {
    flashIfAlreadyVisible(*dock_model_, existing);
    dock_model_->activateTab(existing);
    return existing;
  }
  const auto replace_tab = findActiveGuideInPane(preferred_pane);
  el::dock::TabId tid = replace_tab.valid()
                            ? dock_model_->replaceTab(replace_tab, L"compaction", cid, title, L"file-text",
                                                      kBrowserIconColor, true, true)
                            : dock_model_->openContent(L"compaction", cid, title, L"file-text", true, true,
                                                       preferred_pane, true, kBrowserIconColor);
  syncClosableStates();
  return tid;
}

el::dock::TabId DockWorkbenchState::openTurnDiffReviewTab(TurnDiffReviewTab data,
                                                          el::dock::PaneId preferred_pane) {
  if (!dock_model_) return {};
  if (data.tab_key.empty()) data.tab_key = L"diff-turn-" + std::to_wstring(data.turn);
  const std::wstring cid = data.tab_key;
  const std::wstring title = english_ ? (L"Changes · Turn " + std::to_wstring(data.turn))
                                      : (L"变更审查 · 第 " + std::to_wstring(data.turn) + L" 轮");
  // 若该轮审查页签已存在，保留用户当前选择的并排/行内与折行视图模式
  if (auto it = diff_review_tabs_.find(cid); it != diff_review_tabs_.end()) {
    data.side_by_side = it->second.side_by_side;
    data.word_wrap = it->second.word_wrap;
  }
  diff_review_tabs_[cid] = std::move(data);
  if (auto existing = dock_model_->findContentTab(L"turn_diff", cid); existing.valid()) {
    flashIfAlreadyVisible(*dock_model_, existing);
    dock_model_->activateTab(existing);
    return existing;
  }
  const auto replace_tab = findActiveGuideInPane(preferred_pane);
  el::dock::TabId tid = replace_tab.valid()
                            ? dock_model_->replaceTab(replace_tab, L"turn_diff", cid, title, L"git-compare",
                                                      kFilesIconColor, true, true)
                            : dock_model_->openContent(L"turn_diff", cid, title, L"git-compare", true, true,
                                                       preferred_pane, true, kFilesIconColor);
  syncClosableStates();
  return tid;
}

}  // namespace dsh::ui
