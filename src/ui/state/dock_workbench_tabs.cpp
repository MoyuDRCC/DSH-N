// 右侧多标签工作台（Dock）文件激活、插件、会话、自动化任务、压缩与变更审查页签管理
#include "ui/state/dock_workbench_state.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"

namespace dsh::ui {

namespace {

constexpr el::Color kFilesIconColor{0xFFF5A623u};
constexpr el::Color kBrowserIconColor{0xFF3B82F6u};

// 合并新加载的文件页签：复用原有编辑器/WebView 控制器及用户视图偏好，并递增 reload_rev
OpenFileTab mergePreservingViewPrefs(const OpenFileTab& prev, OpenFileTab fresh) {
  fresh.controller = prev.controller ? prev.controller : el::ui::CodeEditorController::create();
  fresh.webview_ctrl = prev.webview_ctrl;
  if (fresh.preview_kind == FilePreviewKind::Html && !fresh.webview_ctrl) {
    fresh.webview_ctrl = el::ui::WebViewController::create();
  }
  fresh.word_wrap = prev.word_wrap;
  fresh.auto_refresh = prev.auto_refresh;
  if (prev.preview_kind == fresh.preview_kind) {
    fresh.preview_mode = prev.preview_mode;
  }
  if (fresh.load_seq == 0) {
    fresh.load_seq = prev.load_seq;
  }
  fresh.reload_rev = prev.reload_rev + 1;
  return fresh;
}

}  // namespace

void DockWorkbenchState::activateLoadedFileTab(const std::wstring& key,
                                               const std::wstring& title,
                                               std::optional<OpenFileTab> fresh_tab,
                                               size_t flash_line,
                                               el::dock::PaneId preferred_pane,
                                               el::dock::TabId replace_tab) {
  auto existing = open_files_.find(key);
  if (fresh_tab.has_value()) {
    if (existing == open_files_.end()) {
      if (!fresh_tab->controller) fresh_tab->controller = el::ui::CodeEditorController::create();
      if (fresh_tab->preview_kind == FilePreviewKind::Html && !fresh_tab->webview_ctrl) {
        fresh_tab->webview_ctrl = el::ui::WebViewController::create();
      }
      existing = open_files_.emplace(key, std::move(*fresh_tab)).first;
    } else {
      existing->second = mergePreservingViewPrefs(existing->second, std::move(*fresh_tab));
    }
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

  if (flash_line > 0 && tab.has_content && tab.load_failure == FileLoadFailureKind::None) {
    tab.preview_mode = false;
    if (tab.controller) tab.controller->flashLine(flash_line);
  }
}

void DockWorkbenchState::updateFileTabInSession(const std::string& session_key,
                                                const std::wstring& prelim_key,
                                                const std::wstring& final_key,
                                                const std::wstring& title,
                                                OpenFileTab fresh_tab,
                                                size_t flash_line) {
  // 找到发起异步加载时所属会话的 DockModel，避免用户中途切会话后污染新会话布局
  std::shared_ptr<SessionDockSurface> target_surf;
  if (session_key == current_session_key_) {
    target_surf = current_surface_;
  } else if (auto sit = session_surfaces_.find(session_key); sit != session_surfaces_.end()) {
    target_surf = sit->second;
  }

  // 合并或迁移 prelim_key -> final_key，保留控制器与用户视图偏好
  auto src_it = open_files_.find(prelim_key);
  auto dst_it = open_files_.find(final_key);
  if (src_it == open_files_.end() && dst_it == open_files_.end()) return;

  const OpenFileTab& prev = (dst_it != open_files_.end()) ? dst_it->second : src_it->second;
  fresh_tab = mergePreservingViewPrefs(prev, std::move(fresh_tab));

  if (prelim_key != final_key && src_it != open_files_.end()) {
    open_files_.erase(src_it);
  }
  auto [ins_it, _] = open_files_.insert_or_assign(final_key, std::move(fresh_tab));
  OpenFileTab& updated = ins_it->second;

  if (target_surf && target_surf->model && prelim_key != final_key) {
    auto& dm = *target_surf->model;
    const auto prelim_tid = dm.findContentTab(L"file", prelim_key);
    const auto final_tid = dm.findContentTab(L"file", final_key);
    const std::wstring_view icon_name = guessFileIconName(final_key);
    const el::Color icon_color = guessFileIconColor(final_key);
    if (prelim_tid.valid()) {
      if (final_tid.valid() && final_tid != prelim_tid) {
        dm.closeTab(prelim_tid);
        dm.activateTab(final_tid);
      } else {
        dm.replaceTab(prelim_tid, L"file", final_key, title, icon_name, icon_color, true, true);
      }
      saveSessionSurfaceToDisk(session_key, *target_surf);
    }
  }

  if (flash_line > 0 && updated.has_content && updated.load_failure == FileLoadFailureKind::None) {
    updated.preview_mode = false;
    if (updated.controller) updated.controller->flashLine(flash_line);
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
                                                   el::dock::PaneId preferred_pane,
                                                   SubagentTabMeta subagent_meta,
                                                   el::dock::OpenMode open_mode) {
  if (!dock_model_ || session_id.empty()) return {};
  const std::wstring cid = utf::utf8ToWide(session_id);
  const bool has_title = !title.empty();
  const std::wstring lbl = has_title ? std::move(title) : cid;
  if (auto existing = dock_model_->findContentTab(L"session", cid); existing.valid()) {
    if (has_title) dock_model_->updateTabMeta(existing, lbl);
    rememberSubagentTabMeta(session_id, subagent_meta);
    if (open_mode == el::dock::OpenMode::Foreground) {
      if (current_surface_) current_surface_->tab_open_modes.erase(existing.v);
      flashIfAlreadyVisible(*dock_model_, existing);
      dock_model_->activateTab(existing);
    }
    // 后台打开命中已有标签时保持原位不激活（对齐上游 background insertTab 命中语义）
    return existing;
  }
  if (open_mode != el::dock::OpenMode::Foreground) {
    // 后台插入新会话页签：不替换 guide、不 activateTab；insertContent 仅在空窗格兜底选中
    const el::dock::TabId tid = dock_model_->insertContent(
        L"session", cid, lbl, L"message-square", true, true, preferred_pane, kBrowserIconColor);
    if (tid.valid()) {
      if (current_surface_) current_surface_->tab_open_modes[tid.v] = open_mode;
      rememberSubagentTabMeta(session_id, subagent_meta);
      syncClosableStates();
      persistCurrentSessionLayout();
    }
    return tid;
  }
  const auto replace_tab = findActiveGuideInPane(preferred_pane);
  el::dock::TabId tid =
      replace_tab.valid()
          ? dock_model_->replaceTab(replace_tab, L"session", cid, lbl, L"message-square",
                                    kBrowserIconColor, true, true)
          : dock_model_->openContent(L"session", cid, lbl, L"message-square", true, true,
                                     preferred_pane, true, kBrowserIconColor);
  if (tid.valid()) {
    if (current_surface_) current_surface_->tab_open_modes.erase(tid.v);
    rememberSubagentTabMeta(session_id, subagent_meta);
  }
  dock_model_->activateTab(tid);
  syncClosableStates();
  persistCurrentSessionLayout();
  return tid;
}

el::dock::TabId DockWorkbenchState::openSubagentChatTab(std::string_view session_id,
                                                       std::wstring title,
                                                       SubagentTabMeta subagent_meta) {
  if (!dock_model_ || session_id.empty()) return {};
  const std::wstring cid = utf::utf8ToWide(session_id);
  const bool has_title = !title.empty();
  const std::wstring lbl = has_title ? std::move(title) : cid;
  if (auto existing = dock_model_->findContentTab(L"session", cid); existing.valid()) {
    if (has_title) dock_model_->updateTabMeta(existing, lbl);
    // 去重聚焦与标题更新都不丢失子代理资源来源。
    rememberSubagentTabMeta(session_id, subagent_meta);
    flashIfAlreadyVisible(*dock_model_, existing);
    dock_model_->activateTab(existing);
    return existing;
  }
  // 当前聚焦窗格若仍是开始引导页，先遵循其他 open*Tab 的原地替换，避免残留 guide 窗格。
  const el::dock::PaneId focused = dock_model_->state().focusedPane;
  if (findActiveGuideInPane(focused).valid()) {
    return openSessionTab(session_id, lbl, focused, std::move(subagent_meta));
  }
  if (dock_model_->canSplitMore()) {
    const el::dock::TabId tid = dock_model_->splitPaneWithNewTab(
        focused, el::Orientation::Horizontal, L"session", cid, lbl, L"message-square",
        kBrowserIconColor, true, true, true);
    if (tid.valid()) {
      rememberSubagentTabMeta(session_id, subagent_meta);
      dock_model_->activateTab(tid);
      syncClosableStates();
      persistCurrentSessionLayout();
      return tid;
    }
  }
  return openSessionTab(session_id, lbl, {}, std::move(subagent_meta));
}

const SubagentTabMeta* DockWorkbenchState::findSubagentTabMeta(std::string_view session_id) const {
  if (!current_surface_ || session_id.empty()) return nullptr;
  auto it = current_surface_->subagent_tabs.find(std::string(session_id));
  return it == current_surface_->subagent_tabs.end() ? nullptr : &it->second;
}

void DockWorkbenchState::rememberSubagentTabMeta(std::string_view session_id,
                                                 const SubagentTabMeta& meta) {
  if (!current_surface_ || session_id.empty() || meta.empty()) return;
  auto& stored = current_surface_->subagent_tabs[std::string(session_id)];
  // 去重/再次打开时只互补非空字段，保留先前已知的 parent/mode。
  bool changed = false;
  if (!meta.parent_session_id.empty() && stored.parent_session_id != meta.parent_session_id) {
    stored.parent_session_id = meta.parent_session_id;
    changed = true;
  }
  // unknown 只是暂时占位：不能用它覆盖已知的真实 mode，只有已知值才能覆盖。
  const bool incoming_known = !meta.mode.empty() && meta.mode != "unknown";
  if (!meta.mode.empty() && stored.mode != meta.mode &&
      (stored.mode.empty() || stored.mode == "unknown" || incoming_known)) {
    stored.mode = meta.mode;
    changed = true;
  }
  // 已有页签首次补元数据或修正 mode 时也立即进入持久化队列，避免只在关闭前偶然落盘。
  if (changed) persistCurrentSessionLayout();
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
