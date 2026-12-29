#include "ui/state/dock_workbench_state.h"

#include "base/utf.h"
#include "compat/paths.h"
#include "el/core/animation.h"
#include "ui/state/dock_file_ops.h"
#include "ui/model/session_projector.h"
#include "ui/theme/dsh_icons.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <map>
#include <sstream>

namespace dsh::ui {

namespace {

std::string sanitizeSessionFilename(std::string_view session_id) {
  std::string out;
  out.reserve(session_id.size());
  for (char c : session_id) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    out.push_back(ok ? c : '_');
  }
  return out;
}

bool isHeavyDocumentPreviewKind(FilePreviewKind kind) noexcept {
  return kind == FilePreviewKind::OfficePdf ||
         kind == FilePreviewKind::WordDoc ||
         kind == FilePreviewKind::Presentation ||
         kind == FilePreviewKind::Spreadsheet ||
         kind == FilePreviewKind::Pdf;
}

bool isRemotePosixPath(std::wstring_view path) noexcept {
#if defined(_WIN32)
  return !path.empty() && path.front() == L'/' &&
         !(path.size() >= 2 && path[1] == L'/');
#else
  (void)path;
  return false;
#endif
}

// 判定本地绝对路径是否位于当前工作区根目录内（用于恢复标签时准确设置只读权限）
bool isLocalPathInsideWorkspace(const std::filesystem::path& file_path,
                                std::wstring_view workspace_root) {
  if (workspace_root.empty() || isRemotePosixPath(workspace_root)) return false;
  std::error_code ec;
  std::filesystem::path ws = std::filesystem::weakly_canonical(std::filesystem::path(workspace_root), ec);
  if (ec) ws = std::filesystem::path(workspace_root).lexically_normal();
  ec.clear();
  std::filesystem::path fp = std::filesystem::weakly_canonical(file_path, ec);
  if (ec) fp = file_path.lexically_normal();

  std::wstring ws_str = ws.wstring();
  std::wstring fp_str = fp.wstring();
  for (wchar_t& c : ws_str) {
    if (c == L'\\') c = L'/';
#if defined(_WIN32)
    c = static_cast<wchar_t>(std::towlower(c));
#endif
  }
  for (wchar_t& c : fp_str) {
    if (c == L'\\') c = L'/';
#if defined(_WIN32)
    c = static_cast<wchar_t>(std::towlower(c));
#endif
  }
  while (ws_str.size() > 1 && ws_str.back() == L'/') ws_str.pop_back();
  if (ws_str.empty() || fp_str.size() < ws_str.size()) return false;
  if (fp_str.compare(0, ws_str.size(), ws_str) != 0) return false;
  return fp_str.size() == ws_str.size() || fp_str[ws_str.size()] == L'/';
}

}  // namespace

std::filesystem::path DockWorkbenchState::sessionLayoutFilePath(std::string_view session_id) const {
  if (storage_root_.empty() || session_id.empty() || session_id == "__draft__") {
    return {};
  }
  const std::string fname = sanitizeSessionFilename(session_id);
  if (fname.empty()) return {};
  return storage_root_ / "sidebar-right" / (fname + ".json");
}

void DockWorkbenchState::persistCurrentSessionLayout() const {
  if (!current_surface_ || current_session_key_.empty() || current_session_key_ == "__draft__") {
    return;
  }
  schedulePersistSessionLayout(current_session_key_);
}

void DockWorkbenchState::persistSessionLayout(std::string_view session_id) const {
  if (session_id == "__draft__") return;
  if (session_id.empty() || session_id == current_session_key_) {
    persistCurrentSessionLayout();
    return;
  }
  schedulePersistSessionLayout(session_id);
}

void DockWorkbenchState::schedulePersistSessionLayout(std::string_view session_id) const {
  if (session_id.empty() || session_id == "__draft__") return;
  // 存在活跃 UI 窗口时合并防抖 150ms 落盘，消除点击打开文件首帧的同步磁盘写开销
  if (el::currentWindow() == nullptr) {
    if (session_id == current_session_key_) {
      if (current_surface_) saveSessionSurfaceToDisk(session_id, *current_surface_);
    } else if (auto it = session_surfaces_.find(std::string(session_id));
               it != session_surfaces_.end() && it->second) {
      saveSessionSurfaceToDisk(session_id, *it->second);
    }
    return;
  }
  dirty_layout_sessions_.emplace(session_id);
  if (persist_flush_scheduled_) return;
  persist_flush_scheduled_ = true;
  std::weak_ptr<bool> weak_alive = alive_token_;
  el::postDelayed(0.15, [this, weak_alive]() {
    if (weak_alive.expired()) return;
    flushPendingLayoutSaves();
  });
}

void DockWorkbenchState::flushPendingLayoutSaves() const {
  persist_flush_scheduled_ = false;
  if (dirty_layout_sessions_.empty()) return;
  std::unordered_set<std::string> pending;
  pending.swap(dirty_layout_sessions_);
  for (const auto& sid : pending) {
    if (sid == current_session_key_) {
      if (current_surface_) saveSessionSurfaceToDisk(sid, *current_surface_);
    } else if (auto it = session_surfaces_.find(sid); it != session_surfaces_.end() && it->second) {
      saveSessionSurfaceToDisk(sid, *it->second);
    }
  }
}

void DockWorkbenchState::saveSessionSurfaceToDisk(std::string_view session_id,
                                                  const SessionDockSurface& surf) const {
  const auto path = sessionLayoutFilePath(session_id);
  if (path.empty() || !surf.model) return;

  nlohmann::json root;
  root["expanded"] = surf.expanded;
  root["fullscreen"] = surf.fullscreen;

  try {
    root["dock"] = nlohmann::json::parse(surf.model->saveToJson());
  } catch (...) {
    return;
  }

  // 子代理 session 页签复用普通 session 类型，另存资源元数据；只保留仍打开的页签。
  nlohmann::json subagent_tabs_j = nlohmann::json::object();
  for (const auto& [child_sid, meta] : surf.subagent_tabs) {
    if (child_sid.empty()) continue;
    const std::wstring cid = utf::utf8ToWide(child_sid);
    if (!surf.model->findContentTab(L"session", cid).valid()) continue;
    subagent_tabs_j[child_sid] = {
        {"parentSessionId", meta.parent_session_id},
        {"mode", meta.mode},
    };
  }
  if (!subagent_tabs_j.empty()) root["subagentTabs"] = std::move(subagent_tabs_j);

  nlohmann::json browsers_j = nlohmann::json::object();
  nlohmann::json terminals_j = nlohmann::json::object();
  for (const auto& [_, tab] : surf.model->state().tabs) {
    if (tab.kind == L"browser") {
      if (const auto* b = findBrowser(tab.contentId)) {
        const std::wstring saved_url = (b->url == L"about:blank") ? std::wstring{} : b->url;
        nlohmann::json bj = {
            {"url", utf::wideToUtf8(saved_url)},
            {"title", utf::wideToUtf8(b->title)},
        };
        if (b->viewport.active()) {
          bj["viewport"] = {
              {"preset", b->viewport.preset},
              {"width", b->viewport.width},
              {"height", b->viewport.height},
              {"mobile", b->viewport.mobile},
          };
        }
        browsers_j[utf::wideToUtf8(tab.contentId)] = std::move(bj);
      }
    } else if (tab.kind == L"terminal") {
      if (const auto* t = findTerminal(tab.contentId)) {
        terminals_j[utf::wideToUtf8(tab.contentId)] = {
            {"shell", utf::wideToUtf8(t->shell_kind)},
            {"workingDir", utf::wideToUtf8(t->working_dir)},
            {"sshHost", t->ssh_host_id},
            {"sshDir", t->ssh_remote_dir},
        };
      }
    }
  }
  if (!browsers_j.empty()) root["browsers"] = std::move(browsers_j);
  if (!terminals_j.empty()) root["terminals"] = std::move(terminals_j);

  nlohmann::json nav_j = nlohmann::json::object();
  for (const auto& [pid, nav] : surf.pane_nav) {
    nav_j[std::to_string(pid)] = {
        {"open", nav.open},
        {"width", nav.width},
    };
  }
  if (!nav_j.empty()) root["paneNav"] = std::move(nav_j);

  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(path.parent_path()), ec);
  if (ec) return;

  const auto tmp_path = path.wstring() + L".tmp";
  std::ofstream ofs(compat::toNativeLongPath(std::filesystem::path(tmp_path)),
                    std::ios::binary | std::ios::trunc);
  if (!ofs) return;
  const std::string dumped = root.dump(2);
  ofs.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
  ofs.close();
  if (!ofs) return;
  std::filesystem::rename(compat::toNativeLongPath(std::filesystem::path(tmp_path)),
                          compat::toNativeLongPath(path), ec);
  if (ec) {
    ec.clear();
    std::filesystem::remove(compat::toNativeLongPath(path), ec);
    ec.clear();
    std::filesystem::rename(compat::toNativeLongPath(std::filesystem::path(tmp_path)),
                            compat::toNativeLongPath(path), ec);
  }
}

bool DockWorkbenchState::tryLoadSessionSurfaceFromDisk(std::string_view session_id,
                                                       SessionDockSurface& out_surf) {
  const auto path = sessionLayoutFilePath(session_id);
  if (path.empty()) return false;
  std::error_code ec;
  if (!std::filesystem::exists(compat::toNativeLongPath(path), ec) || ec) return false;

  std::ifstream ifs(compat::toNativeLongPath(path), std::ios::binary);
  if (!ifs) return false;
  std::ostringstream ss;
  ss << ifs.rdbuf();

  nlohmann::json root;
  try {
    root = nlohmann::json::parse(ss.str());
  } catch (...) {
    return false;
  }
  if (!root.is_object() || !root.contains("dock")) return false;

  if (!out_surf.model) out_surf.model = createEmptySessionModel();
  if (!out_surf.model->loadFromJson(root["dock"].dump())) {
    return false;
  }
  out_surf.model->setMaxDockedPanes(2);
  out_surf.expanded = root.value("expanded", false);
  out_surf.fullscreen = root.value("fullscreen", false);

  if (root.contains("subagentTabs") && root["subagentTabs"].is_object()) {
    for (const auto& [child_sid, meta_j] : root["subagentTabs"].items()) {
      if (child_sid.empty() || !meta_j.is_object()) continue;
      SubagentTabMeta meta;
      meta.parent_session_id = meta_j.value("parentSessionId", std::string{});
      meta.mode = meta_j.value("mode", std::string{});
      if (!meta.empty()) out_surf.subagent_tabs[child_sid] = std::move(meta);
    }
  }

  if (root.contains("paneNav") && root["paneNav"].is_object()) {
    for (const auto& [k, v] : root["paneNav"].items()) {
      if (!v.is_object()) continue;
      try {
        const uint64_t pid = std::stoull(k);
        PaneNavigatorState nav;
        nav.open = v.value("open", false);
        nav.width = std::clamp(v.value("width", 260.f), 180.f, 520.f);
        out_surf.pane_nav[pid] = std::move(nav);
      } catch (...) {
      }
    }
  }

  // 先预填跨重启恢复的浏览器与终端元数据，供 hydrateRestoredTabs 接管
  const std::string sid(session_id);
  if (root.contains("browsers") && root["browsers"].is_object()) {
    for (const auto& [cid_u8, bj] : root["browsers"].items()) {
      if (!bj.is_object()) continue;
      const std::wstring cid = utf::utf8ToWide(cid_u8);
      if (browsers_.contains(cid)) continue;
      BrowserTabState bst;
      bst.tab_key = cid;
      bst.owner_session_id = sid;
      bst.url = utf::utf8ToWide(bj.value("url", std::string{}));
      bst.draft_url = bst.url;
      bst.title = utf::utf8ToWide(bj.value("title", std::string{}));
      if (bst.title.empty()) bst.title = builtinTitle(L"浏览器", L"Browser");
      bst.needs_restore = !bst.url.empty();
      if (bj.contains("viewport") && bj["viewport"].is_object()) {
        const auto& vj = bj["viewport"];
        plugin::BrowserViewportSpec spec;
        if (vj.contains("preset") && vj["preset"].is_string()) {
          spec.preset = vj["preset"].get<std::string>();
        } else {
          spec.preset.clear();
        }
        if (vj.contains("width") && vj["width"].is_number_integer()) spec.width = vj["width"].get<int>();
        if (vj.contains("height") && vj["height"].is_number_integer()) spec.height = vj["height"].get<int>();
        if (vj.contains("mobile") && vj["mobile"].is_boolean()) spec.mobile = vj["mobile"].get<bool>();
        bst.viewport = plugin::normalizeBrowserViewportSpec(std::move(spec));
      }
      // 仅预填轻量元数据，WebViewController 与视口下发延迟到首次物化（ensureTabMaterialized）
      browsers_.emplace(cid, std::move(bst));
    }
  }
  if (root.contains("terminals") && root["terminals"].is_object()) {
    for (const auto& [cid_u8, tj] : root["terminals"].items()) {
      if (!tj.is_object()) continue;
      const std::wstring cid = utf::utf8ToWide(cid_u8);
      if (terminals_.contains(cid)) continue;
      auto st = std::make_unique<TerminalTabState>();
      st->content_id = cid;
      st->shell_kind = utf::utf8ToWide(tj.value("shell", std::string{}));
      st->working_dir = utf::utf8ToWide(tj.value("workingDir", std::string{}));
      st->ssh_host_id = tj.value("sshHost", std::string{});
      st->ssh_remote_dir = tj.value("sshDir", std::string{});
      st->restored_missing = true;
      st->exited = true;
      // TerminalModel 同样延迟到首次物化，避免后台恢复标签提前分配终端缓冲
      terminals_.emplace(cid, std::move(st));
    }
  }

  hydrateRestoredTabs(sid, *out_surf.model, out_surf.expanded);
  for (auto it = out_surf.subagent_tabs.begin(); it != out_surf.subagent_tabs.end();) {
    if (out_surf.model->findContentTab(L"session", utf::utf8ToWide(it->first)).valid()) ++it;
    else it = out_surf.subagent_tabs.erase(it);
  }

  // 过滤瞬态/失效标签后若停靠区为空，确保收起且退出全屏
  if (countDockedTabs(*out_surf.model) == 0) {
    out_surf.expanded = false;
    out_surf.fullscreen = false;
  }
  return true;
}

void DockWorkbenchState::hydrateRestoredTabs(const std::string& session_id, el::dock::DockModel& model,
                                            bool surface_expanded) {
  std::vector<el::dock::TabId> to_close;
  for (const auto& tid : model.allTabsOrdered()) {
    const auto* tab = model.findTab(tid);
    if (!tab) continue;
    if (tab->kind == L"compaction" || tab->kind == L"turn_diff") {
      // 瞬态审查/压缩摘要标签不跨进程持久化
      to_close.push_back(tid);
    } else if (tab->kind == L"file") {
      // 非当前可见的文件标签延迟到首次 renderTab 物化，不预建控制器/读盘，也不进异步恢复队列；
      // 后台会话（session_id 非当前会话）整表只恢复轻量元数据，避免污染全局异步恢复队列
      const auto owner = model.ownerPaneOf(tid);
      const auto* pane = model.findPane(owner);
      const bool visible = session_id == current_session_key_ && pane && pane->activeTab == tid &&
                           (pane->isFloat || surface_expanded);
      if (visible && materializeRestoredFileIfNeeded(tab->contentId)) {
        pending_async_restore_files_.push_back(tab->contentId);
      }
    } else if (tab->kind == L"browser") {
      if (!browsers_.contains(tab->contentId)) {
        BrowserTabState bst;
        bst.tab_key = tab->contentId;
        bst.owner_session_id = session_id;
        bst.title = tab->title.empty() ? builtinTitle(L"浏览器", L"Browser") : tab->title;
        browsers_.emplace(tab->contentId, std::move(bst));
      }
    } else if (tab->kind == L"terminal") {
      if (!terminals_.contains(tab->contentId)) {
        auto st = std::make_unique<TerminalTabState>();
        st->content_id = tab->contentId;
        st->shell_kind = preferred_shell_;
        st->restored_missing = true;
        st->exited = true;
        terminals_.emplace(tab->contentId, std::move(st));
      }
    }
  }
  for (el::dock::TabId tid : to_close) {
    model.closeTab(tid);
  }
}

bool DockWorkbenchState::materializeRestoredFileIfNeeded(const std::wstring& content_id) {
  if (open_files_.contains(content_id)) return false;
  // 远端资源键（或旧版裸 POSIX 路径）不走本地文件系统探测，先挂加载态并交由异步队列补拉
  std::string restore_host;
  std::wstring restore_path(content_id);
  const bool keyed_remote = parseRemoteFileResourceKey(content_id, restore_host, restore_path);
  if (keyed_remote || isRemotePosixPath(content_id)) {
    OpenFileTab ft = makeLoadingFileTab(restore_path, false, true);
    ft.host_id = restore_host;
    ft.controller = el::ui::CodeEditorController::create();
    if (ft.preview_kind == FilePreviewKind::Html) {
      ft.webview_ctrl = el::ui::WebViewController::create();
    }
    open_files_.emplace(content_id, std::move(ft));
    return true;
  }
  std::filesystem::path fp(content_id);
  const bool outside_ws = !isLocalPathInsideWorkspace(fp, active_workspace_root_);
  std::error_code ec;
  const auto native_p = compat::toNativeLongPath(fp);
  if (fp.is_absolute() && std::filesystem::exists(native_p, ec) && !ec) {
    if (std::filesystem::is_regular_file(native_p, ec) && !ec) {
      // 本地重型文档（Office / Excel / PDF）恢复时统一交由后台异步队列加载，避免阻塞 UI 线程
      const FilePreviewKind restore_kind = detectFilePreviewKind(content_id);
      if (isHeavyDocumentPreviewKind(restore_kind)) {
        OpenFileTab ft = makeLoadingFileTab(content_id, outside_ws, false);
        ft.controller = el::ui::CodeEditorController::create();
        open_files_.emplace(content_id, std::move(ft));
        return true;
      }
      if (auto loaded = loadLocalReadOnlyFileTab(fp, cache_root_); loaded) {
        OpenFileTab ft = std::move(*loaded);
        ft.read_only = outside_ws;
        if (!ft.controller) ft.controller = el::ui::CodeEditorController::create();
        if (ft.preview_kind == FilePreviewKind::Html && !ft.webview_ctrl) {
          ft.webview_ctrl = el::ui::WebViewController::create();
        }
        open_files_.emplace(content_id, std::move(ft));
      } else {
        OpenFileTab ft = makeFailedFileTab(content_id, classifyFileLoadFailure(loaded.error()),
                                           utf::utf8ToWide(loaded.error().message), outside_ws,
                                           parseFileTooLargeLimitBytes(loaded.error()));
        ft.controller = el::ui::CodeEditorController::create();
        open_files_.emplace(content_id, std::move(ft));
      }
    } else {
      OpenFileTab ft = makeFailedFileTab(content_id, FileLoadFailureKind::NotRegularFile, {}, outside_ws);
      ft.controller = el::ui::CodeEditorController::create();
      open_files_.emplace(content_id, std::move(ft));
    }
  } else {
    // 文件已被移动或删除时保留标签页，在右侧展示居中缺失提示而非静默关闭
    OpenFileTab ft = makeFailedFileTab(content_id, FileLoadFailureKind::NotFound, {}, outside_ws);
    ft.controller = el::ui::CodeEditorController::create();
    open_files_.emplace(content_id, std::move(ft));
  }
  return false;
}

bool DockWorkbenchState::ensureTabMaterialized(const el::dock::DockTab& tab) {
  if (tab.kind == L"browser") {
    auto it = browsers_.find(tab.contentId);
    if (it == browsers_.end()) {
      BrowserTabState bst;
      bst.tab_key = tab.contentId;
      bst.owner_session_id = current_session_key_;
      bst.title = tab.title.empty() ? builtinTitle(L"浏览器", L"Browser") : tab.title;
      it = browsers_.emplace(tab.contentId, std::move(bst)).first;
    }
    if (!it->second.controller) {
      it->second.controller = el::ui::WebViewController::create();
      if (it->second.viewport.active() && it->second.controller) {
        it->second.controller->setVirtualViewport(toElVirtualViewport(it->second.viewport));
      }
    }
  } else if (tab.kind == L"terminal") {
    auto it = terminals_.find(tab.contentId);
    if (it == terminals_.end()) {
      auto st = std::make_unique<TerminalTabState>();
      st->content_id = tab.contentId;
      st->shell_kind = preferred_shell_;
      st->restored_missing = true;
      st->exited = true;
      it = terminals_.emplace(tab.contentId, std::move(st)).first;
    }
    if (it->second && !it->second->model) {
      it->second->model = std::make_shared<el::terminal::TerminalModel>();
    }
  } else if (tab.kind == L"file") {
    if (!open_files_.contains(tab.contentId)) {
      return materializeRestoredFileIfNeeded(tab.contentId);
    }
    OpenFileTab& ft = open_files_[tab.contentId];
    // 已处于加载态但尚未发起过异步重载（如恢复队列未消费）时，由首次渲染补触发重载
    if (ft.loading && ft.load_seq == 0 && !ft.reload_in_flight) return true;
    if (!ft.controller) ft.controller = el::ui::CodeEditorController::create();
    if (ft.preview_kind == FilePreviewKind::Html && !ft.webview_ctrl) {
      ft.webview_ctrl = el::ui::WebViewController::create();
    }
  }
  return false;
}


bool DockWorkbenchState::pollLocalOpenFilesExternalChanges(agent::IExecutionWorld* world) {
  bool any_changed = false;
  for (auto& [_, tab] : open_files_) {
    if (tab.loading || tab.is_remote || tab.local_preview_path != tab.path) continue;
    std::error_code ec;
    const auto native_p = compat::toNativeLongPath(std::filesystem::path(tab.path));
    const bool exists = std::filesystem::exists(native_p, ec) && !ec;
    if (!exists) {
      // 文件已被删除或移动：已有内容时挂元数据失败横幅，无内容时切入 NotFound 空态
      if (tab.has_content) {
        if (tab.meta_failure != FileLoadFailureKind::NotFound) {
          tab.meta_failure = FileLoadFailureKind::NotFound;
          tab.meta_failure_msg.clear();
          any_changed = true;
        }
      } else if (tab.load_failure != FileLoadFailureKind::NotFound) {
        tab.load_failure = FileLoadFailureKind::NotFound;
        tab.load_failure_msg.clear();
        any_changed = true;
      }
      continue;
    }

    ec.clear();
    const bool is_reg = std::filesystem::is_regular_file(native_p, ec) && !ec;
    if (!is_reg) {
      // 文件被替换为目录或非常规条目：切换为 NotRegularFile 状态
      if (tab.has_content) {
        if (tab.meta_failure != FileLoadFailureKind::NotRegularFile) {
          tab.meta_failure = FileLoadFailureKind::NotRegularFile;
          tab.meta_failure_msg.clear();
          any_changed = true;
        }
      } else if (tab.load_failure != FileLoadFailureKind::NotRegularFile) {
        tab.load_failure = FileLoadFailureKind::NotRegularFile;
        tab.load_failure_msg.clear();
        any_changed = true;
      }
      continue;
    }

    // 常规文件存在：若之前处于缺失或非常规文件失败态则自动清除或自动恢复加载
    if (tab.meta_failure == FileLoadFailureKind::NotFound ||
        tab.meta_failure == FileLoadFailureKind::NotRegularFile) {
      tab.meta_failure = FileLoadFailureKind::None;
      tab.meta_failure_msg.clear();
      any_changed = true;
    }
    if (!tab.has_content &&
        (tab.load_failure == FileLoadFailureKind::NotFound ||
         tab.load_failure == FileLoadFailureKind::NotRegularFile) &&
        tab.auto_refresh && world != nullptr && !world->isRemote() &&
        !isHeavyDocumentPreviewKind(tab.preview_kind)) {
      if (reloadOpenFileTab(*world, cache_root_, tab)) {
        if (tab.preview_kind == FilePreviewKind::Html && tab.preview_mode && tab.webview_ctrl) {
          tab.webview_ctrl->reload();
        }
        any_changed = true;
      }
      continue;
    }

    if (tab.disk_mtime_ns == 0) continue;
    ec.clear();
    const auto wt = std::filesystem::last_write_time(native_p, ec);
    if (ec) continue;
    const int64_t cur_mtime = wt.time_since_epoch().count();
    ec.clear();
    const uint64_t cur_sz = std::filesystem::file_size(native_p, ec);
    if (ec) continue;
    if (cur_mtime != tab.disk_mtime_ns || cur_sz != tab.disk_size) {
      // autoRefresh：未有本地未保存修改且启用自动刷新时直接原地重载，重型文档则展示更新横幅避免卡顿轮询帧
      if (tab.auto_refresh && !tab.dirty && world != nullptr && !world->isRemote() &&
          !isHeavyDocumentPreviewKind(tab.preview_kind)) {
        if (reloadOpenFileTab(*world, cache_root_, tab)) {
          if (tab.preview_kind == FilePreviewKind::Html && tab.preview_mode && tab.webview_ctrl) {
            tab.webview_ctrl->reload();
          }
          any_changed = true;
        }
      } else if (!tab.externally_modified) {
        tab.externally_modified = true;
        any_changed = true;
      }
    }
  }
  return any_changed;
}

void DockWorkbenchState::openWorkspaceFileAsync(
    ThreadPool& pool,
    std::shared_ptr<agent::IExecutionWorld> world,
    std::wstring_view rel_or_abs_path,
    size_t flash_line,
    el::dock::PaneId preferred_pane,
    PostUiFn post_ui,
    std::function<void(Result<void>)> on_done,
    el::dock::TabId replace_tab) {
  if (!world) {
    if (on_done) on_done(Error::make(ErrorDomain::Io, "NO_WORLD", "Workspace world unavailable"));
    return;
  }
  const std::wstring req_w(rel_or_abs_path);
  const std::string p_utf8 = utf::wideToUtf8(req_w);

  // 本地工作区打开逻辑：无论文件是否存在，都在右侧打开文件页签并呈现对应状态
  if (!world->isRemote()) {
    std::wstring key;
    bool local_outside_ro = false;
    auto rp = world->resolveWorldPath(p_utf8, false);
    if (rp) {
      key = utf::utf8ToWide(*rp);
    } else {
      std::filesystem::path raw_fs(req_w);
      if (raw_fs.is_absolute()) {
        std::error_code ec;
        std::filesystem::path canon = std::filesystem::weakly_canonical(raw_fs, ec);
        if (ec) canon = raw_fs.lexically_normal();
        key = canon.wstring();
        local_outside_ro = true;
      } else {
        std::filesystem::path base(utf::utf8ToWide(world->workspaceRoot()));
        key = (base / raw_fs).lexically_normal().wstring();
        local_outside_ro = true;
      }
    }

    std::error_code ec;
    const auto native_k = compat::toNativeLongPath(std::filesystem::path(key));
    const bool exists = std::filesystem::exists(native_k, ec) && !ec;
    ec.clear();
    const bool is_dir = exists && std::filesystem::is_directory(native_k, ec) && !ec;
    if (is_dir) {
      if (local_outside_ro) {
        openExternal(key);
      } else {
        const std::string rel_u8 = stripWorkspacePrefixUtf8(utf::wideToUtf8(key), world->workspaceRoot());
        revealWorkspaceDirInFilesTab(utf::utf8ToWide(rel_u8));
      }
      if (on_done) on_done(Result<void>::success());
      return;
    }

    std::wstring title = extractFileLeafName(key);
    if (title.empty()) title = key;

    // 已打开标签再次被触发：即时探测文件存在性与内容变化（被删 -> 顶栏提示或空态；已恢复/变更 -> 按需重载）
    if (auto it = open_files_.find(key); it != open_files_.end()) {
      OpenFileTab& cur = it->second;
      if (!exists) {
        if (cur.has_content) {
          cur.meta_failure = FileLoadFailureKind::NotFound;
          cur.meta_failure_msg.clear();
        } else {
          cur.load_failure = FileLoadFailureKind::NotFound;
          cur.load_failure_msg.clear();
        }
        activateLoadedFileTab(key, title, std::nullopt, flash_line, preferred_pane, replace_tab);
        if (on_done) on_done(Result<void>::success());
        return;
      }
      ec.clear();
      const bool is_reg = std::filesystem::is_regular_file(native_k, ec) && !ec;
      if (!is_reg) {
        if (cur.has_content) {
          cur.meta_failure = FileLoadFailureKind::NotRegularFile;
          cur.meta_failure_msg.clear();
        } else {
          cur.load_failure = FileLoadFailureKind::NotRegularFile;
          cur.load_failure_msg.clear();
        }
        activateLoadedFileTab(key, title, std::nullopt, flash_line, preferred_pane, replace_tab);
        if (on_done) on_done(Result<void>::success());
        return;
      }
      if (cur.loading) {
        // 正在后台加载中：直接激活现有页签，不重复派发工作线程
        activateLoadedFileTab(key, title, std::nullopt, flash_line, preferred_pane, replace_tab);
        if (on_done) on_done(Result<void>::success());
        return;
      }
      if (!cur.has_content && cur.load_failure != FileLoadFailureKind::None) {
        // 此前文件缺失或失败，如今已恢复存在：继续向下重新加载内容
      } else {
        const bool was_missing_banner =
            (cur.meta_failure == FileLoadFailureKind::NotFound ||
             cur.meta_failure == FileLoadFailureKind::NotRegularFile);
        if (was_missing_banner) {
          cur.meta_failure = FileLoadFailureKind::None;
          cur.meta_failure_msg.clear();
        }
        bool disk_changed = was_missing_banner;
        if (!disk_changed && cur.disk_mtime_ns != 0) {
          ec.clear();
          const auto wt = std::filesystem::last_write_time(native_k, ec);
          if (!ec && wt.time_since_epoch().count() != cur.disk_mtime_ns) disk_changed = true;
          ec.clear();
          const auto fsz = std::filesystem::file_size(native_k, ec);
          if (!ec && fsz != cur.disk_size) disk_changed = true;
        }
        bool trigger_async_reload = false;
        if (disk_changed) {
          if (cur.auto_refresh && !cur.dirty && !isHeavyDocumentPreviewKind(cur.preview_kind)) {
            if (post_ui) {
              trigger_async_reload = true;
            } else if (reloadOpenFileTab(*world, cache_root_, cur) &&
                       cur.preview_kind == FilePreviewKind::Html && cur.preview_mode && cur.webview_ctrl) {
              cur.webview_ctrl->reload();
            }
          } else {
            cur.externally_modified = true;
          }
        }
        activateLoadedFileTab(key, title, std::nullopt, flash_line, preferred_pane, replace_tab);
        if (on_done) on_done(Result<void>::success());
        if (trigger_async_reload) {
          reloadOpenFileAsync(pool, std::move(world), key, std::move(post_ui), {});
        }
        return;
      }
    }

    if (!exists) {
      activateLoadedFileTab(key, title, makeFailedFileTab(key, FileLoadFailureKind::NotFound, {}, local_outside_ro),
                            flash_line, preferred_pane, replace_tab);
      if (on_done) on_done(Result<void>::success());
      return;
    }
    ec.clear();
    if (!std::filesystem::is_regular_file(native_k, ec) || ec) {
      activateLoadedFileTab(key, title, makeFailedFileTab(key, FileLoadFailureKind::NotRegularFile, {}, local_outside_ro),
                            flash_line, preferred_pane, replace_tab);
      if (on_done) on_done(Result<void>::success());
      return;
    }

    // 所有本地文件统一先在点击首帧展开右侧并挂加载态，再由后台线程池读盘与解析（含 Excel/Word/PPT/PDF/代码/Markdown）
    if (post_ui) {
      const std::string owner_session = current_session_key_;
      OpenFileTab loading_tab = makeLoadingFileTab(key, local_outside_ro, false);
      const uint64_t seq = ++file_load_seq_;
      loading_tab.load_seq = seq;
      activateLoadedFileTab(key, title, std::move(loading_tab), flash_line, preferred_pane, replace_tab);
      if (on_done) on_done(Result<void>::success());
      const std::filesystem::path cache_dir = cache_root_;
      std::weak_ptr<bool> weak_alive = alive_token_;
      pool.post([this, weak_alive, owner_session, world = std::move(world), cache_dir, req_w, key, title,
                 local_outside_ro, flash_line, seq, post_ui = std::move(post_ui)]() mutable {
        auto loaded = local_outside_ro
                          ? loadLocalReadOnlyFileTab(std::filesystem::path(key), cache_dir)
                          : loadNewWorkspaceFileTab(*world, cache_dir, req_w, key);
        post_ui([this, weak_alive, owner_session, key, title, local_outside_ro, flash_line, seq,
                 loaded = std::move(loaded)]() mutable {
          if (weak_alive.expired()) return;
          auto it = open_files_.find(key);
          if (it == open_files_.end() || it->second.load_seq != seq) return;
          if (!loaded) {
            OpenFileTab failed = makeFailedFileTab(key, classifyFileLoadFailure(loaded.error()),
                                                   utf::utf8ToWide(loaded.error().message), local_outside_ro,
                                                   parseFileTooLargeLimitBytes(loaded.error()));
            failed.load_seq = seq;
            updateFileTabInSession(owner_session, key, key, title, std::move(failed), 0);
          } else {
            loaded->load_seq = seq;
            updateFileTabInSession(owner_session, key, key, title, std::move(loaded.value()), flash_line);
          }
        }, el::PostScope::Recompose);
      });
      return;
    }

    auto loaded = local_outside_ro
                      ? loadLocalReadOnlyFileTab(std::filesystem::path(key), cache_root_)
                      : loadNewWorkspaceFileTab(*world, cache_root_, req_w, key);
    if (!loaded) {
      activateLoadedFileTab(key, title,
                            makeFailedFileTab(key, classifyFileLoadFailure(loaded.error()),
                                              utf::utf8ToWide(loaded.error().message), local_outside_ro,
                                              parseFileTooLargeLimitBytes(loaded.error())),
                            0, preferred_pane, replace_tab);
      if (on_done) on_done(Result<void>::success());
      return;
    }
    activateLoadedFileTab(key, title, std::move(loaded.value()), flash_line, preferred_pane, replace_tab);
    if (on_done) on_done(Result<void>::success());
    return;
  }

  // 远程 SFTP 工作区：资源键按当前 hostId 分区（ssh://<hostId><远端路径>）；若已打开且无失败态则直接激活，
  // 否则先以居中加载态打开页签，后台完成后回填并校正规范路径键，使本地/远端及跨主机同名路径互不命中。
  const std::string remote_host = world->executionHostId();
  std::wstring prelim_path = req_w;
  if (auto rp = world->resolveWorldPath(p_utf8, false); rp) {
    prelim_path = utf::utf8ToWide(*rp);
  }
  const std::wstring prelim_key = makeFileResourceKey(remote_host, prelim_path);
  if (auto it = open_files_.find(prelim_key);
      it != open_files_.end() &&
      (it->second.has_content || it->second.loading ||
       (it->second.preview_kind == FilePreviewKind::UnsupportedBinary &&
        it->second.load_failure == FileLoadFailureKind::None))) {
    std::wstring title = extractFileLeafName(prelim_path);
    if (title.empty()) title = prelim_path;
    activateLoadedFileTab(prelim_key, title, std::nullopt, flash_line, preferred_pane, replace_tab);
    if (on_done) on_done(Result<void>::success());
    return;
  }

  const std::string owner_session = current_session_key_;
  std::wstring prelim_title = extractFileLeafName(prelim_path);
  if (prelim_title.empty()) prelim_title = prelim_path;
  OpenFileTab remote_loading = makeLoadingFileTab(prelim_path, false, true);
  remote_loading.host_id = remote_host;
  const uint64_t remote_seq = ++file_load_seq_;
  remote_loading.load_seq = remote_seq;
  activateLoadedFileTab(prelim_key, prelim_title, std::move(remote_loading),
                        flash_line, preferred_pane, replace_tab);
  if (on_done) on_done(Result<void>::success());

  const std::filesystem::path cache_dir = cache_root_;
  std::weak_ptr<bool> weak_alive = alive_token_;
  pool.post([this, weak_alive, owner_session, world = std::move(world), cache_dir, req_w, p_utf8, prelim_path,
             prelim_key, remote_host, flash_line, remote_seq, post_ui = std::move(post_ui)]() mutable {
    auto loaded = loadNewWorkspaceFileTab(*world, cache_dir, req_w, prelim_path);
    std::wstring final_path = prelim_path;
    if (auto rp_post = world->resolveWorldPath(p_utf8, false); rp_post) {
      final_path = utf::utf8ToWide(*rp_post);
      if (loaded) loaded->path = final_path;
    }
    const std::wstring key = makeFileResourceKey(remote_host, final_path);
    std::wstring title = extractFileLeafName(final_path);
    if (title.empty()) title = final_path;
    if (!post_ui) return;
    post_ui([this, weak_alive, owner_session, prelim_key, key, final_path, remote_host, title, flash_line, remote_seq,
             loaded = std::move(loaded)]() mutable {
      if (weak_alive.expired()) return;
      auto pit = open_files_.find(prelim_key);
      auto kit = open_files_.find(key);
      if (pit == open_files_.end() && kit == open_files_.end()) return;
      const uint64_t live_seq = (kit != open_files_.end()) ? kit->second.load_seq : pit->second.load_seq;
      if (live_seq != remote_seq) return;
      if (!loaded) {
        OpenFileTab failed = makeFailedFileTab(final_path, classifyFileLoadFailure(loaded.error()),
                                               utf::utf8ToWide(loaded.error().message), false,
                                               parseFileTooLargeLimitBytes(loaded.error()));
        failed.is_remote = true;
        failed.host_id = remote_host;
        failed.file_url.clear();
        failed.local_preview_path.clear();
        failed.load_seq = remote_seq;
        updateFileTabInSession(owner_session, prelim_key, key, title, std::move(failed), 0);
      } else {
        loaded->is_remote = true;
        loaded->host_id = remote_host;
        loaded->load_seq = remote_seq;
        updateFileTabInSession(owner_session, prelim_key, key, title, std::move(loaded.value()), flash_line);
      }
    }, el::PostScope::Recompose);
  });
}

void DockWorkbenchState::reloadOpenFileAsync(
    ThreadPool& pool,
    std::shared_ptr<agent::IExecutionWorld> world,
    std::wstring_view content_id,
    PostUiFn post_ui,
    std::function<void(Result<void>)> on_done) {
  auto it = open_files_.find(std::wstring(content_id));
  if (it == open_files_.end() || !world) {
    if (on_done) on_done(Result<void>::success());
    return;
  }

  // 无 UI 回调（如无头单测）时退回同步重载；正常 UI 下所有本地与远程文件均走后台线程池重载
  if (!post_ui) {
    auto res = reloadOpenFileTab(*world, cache_root_, it->second);
    if (res && it->second.preview_kind == FilePreviewKind::Html &&
        it->second.preview_mode && it->second.webview_ctrl) {
      it->second.webview_ctrl->reload();
    }
    if (on_done) on_done(std::move(res));
    return;
  }

  // 异步重载：防重复并发提交，更新加载时间戳与代数，后台完成后回填新内容或失败空态
  const std::wstring cid(content_id);
  OpenFileTab& cur_tab = it->second;
  if (cur_tab.reload_in_flight) {
    if (on_done) on_done(Result<void>::success());
    return;
  }
  const uint64_t seq = ++file_load_seq_;
  cur_tab.load_seq = seq;
  cur_tab.reload_in_flight = true;
  cur_tab.loading = true;
  cur_tab.loading_started_ms = el::animationNowMs();
  cur_tab.has_content = false;
  cur_tab.load_failure = FileLoadFailureKind::None;
  cur_tab.load_failure_msg.clear();
  cur_tab.meta_failure = FileLoadFailureKind::None;
  cur_tab.meta_failure_msg.clear();
  cur_tab.externally_modified = false;

  OpenFileTab snap;
  snap.path = cur_tab.path;
  snap.local_preview_path = cur_tab.local_preview_path;
  snap.file_url = cur_tab.file_url;
  snap.preview_kind = cur_tab.preview_kind;
  snap.binary_spreadsheet = cur_tab.binary_spreadsheet;
  snap.read_only = cur_tab.read_only;
  snap.is_remote = cur_tab.is_remote;
  snap.host_id = cur_tab.host_id;
  const std::filesystem::path cache_dir = cache_root_;
  std::weak_ptr<bool> weak_alive = alive_token_;

  pool.post([this, weak_alive, world = std::move(world), cache_dir, cid, seq, snap = std::move(snap),
             post_ui = std::move(post_ui), on_done = std::move(on_done)]() mutable {
    auto res = reloadOpenFileTab(*world, cache_dir, snap);
    post_ui([this, weak_alive, cid, seq, snap = std::move(snap), res = std::move(res),
             on_done = std::move(on_done)]() mutable {
      if (weak_alive.expired()) return;
      if (auto* cur = findOpenFileMut(cid); cur && cur->load_seq == seq) {
        cur->loading = false;
        cur->reload_in_flight = false;
        cur->content = std::move(snap.content);
        cur->local_preview_path = std::move(snap.local_preview_path);
        cur->file_url = std::move(snap.file_url);
        cur->pdf_doc = std::move(snap.pdf_doc);
        cur->workbook = std::move(snap.workbook);
        cur->word_doc = std::move(snap.word_doc);
        cur->ppt_doc = std::move(snap.ppt_doc);
        cur->office_pdf_error = std::move(snap.office_pdf_error);
        cur->truncated = snap.truncated;
        cur->total_bytes = snap.total_bytes;
        cur->has_content = snap.has_content;
        cur->load_failure = snap.load_failure;
        cur->load_failure_msg = std::move(snap.load_failure_msg);
        cur->load_failure_limit_bytes = snap.load_failure_limit_bytes;
        cur->meta_failure = snap.meta_failure;
        cur->meta_failure_msg = std::move(snap.meta_failure_msg);
        cur->is_remote = snap.is_remote;
        cur->host_id = std::move(snap.host_id);
        cur->disk_mtime_ns = snap.disk_mtime_ns;
        cur->disk_size = snap.disk_size;
        cur->dirty = false;
        cur->externally_modified = false;
        ++cur->reload_rev;
        if (res && cur->preview_kind == FilePreviewKind::Html && cur->preview_mode && cur->webview_ctrl) {
          cur->webview_ctrl->reload();
        }
      }
      if (on_done) on_done(std::move(res));
    }, el::PostScope::Recompose);
  });
}

Result<void> DockWorkbenchState::openConfigFile(const std::filesystem::path& dsh_home,
                                                compat::ConfigStore& cfg_store,
                                                const compat::NativeUiConfig& current_cfg) {
  std::wstring key;
  std::wstring title;
  auto loaded = loadOrRefreshConfigFileTab(dsh_home, cfg_store, current_cfg, open_files_, key, title);
  if (!loaded) return loaded.error();

  if (auto existing = dock_model_->findContentTab(L"file", key); existing.valid()) {
    flashIfAlreadyVisible(*dock_model_, existing);
    dock_model_->activateTab(existing);
  } else {
    auto tid = dock_model_->openContent(L"file", key, title, guessFileIconName(key), true, true,
                                        {}, true, guessFileIconColor(key));
    dock_model_->activateTab(tid);
  }
  syncClosableStates();
  persistCurrentSessionLayout();
  return Result<void>::success();
}

void DockWorkbenchState::saveOpenFileAsync(
    ThreadPool& pool,
    std::shared_ptr<agent::IExecutionWorld> world,
    std::wstring_view content_id,
    PostUiFn post_ui,
    std::function<void(Result<void>)> on_done) {
  auto it = open_files_.find(std::wstring(content_id));
  if (it == open_files_.end() || !world) {
    if (on_done) on_done(Error::make(ErrorDomain::Io, "TAB_NOT_FOUND", "Open file tab not found"));
    return;
  }
  if (it->second.isReadOnly()) {
    if (on_done) {
      on_done(Error::make(ErrorDomain::Sandbox, "READ_ONLY_FILE",
                          it->second.truncated ? "Truncated large file is read-only" : "External file is read-only"));
    }
    return;
  }

  if (!world->isRemote()) {
    auto res = saveOpenFileTab(*world, it->second);
    if (res && it->second.preview_kind == FilePreviewKind::Html && it->second.webview_ctrl) {
      it->second.webview_ctrl->reload();
    }
    if (on_done) on_done(std::move(res));
    return;
  }

  const std::wstring cid(content_id);
  OpenFileTab snap;
  snap.path = it->second.path;
  snap.local_preview_path = it->second.local_preview_path;
  snap.preview_kind = it->second.preview_kind;
  snap.binary_spreadsheet = it->second.binary_spreadsheet;
  snap.has_content = it->second.has_content;
  snap.is_remote = it->second.is_remote;
  snap.content = it->second.content;

  std::weak_ptr<bool> weak_alive = alive_token_;
  pool.post([this, weak_alive, world = std::move(world), cid, snap = std::move(snap),
             post_ui = std::move(post_ui), on_done = std::move(on_done)]() mutable {
    auto res = saveOpenFileTab(*world, snap);
    if (!post_ui) return;
    post_ui([this, weak_alive, cid, res = std::move(res), wb = snap.workbook,
             on_done = std::move(on_done)]() mutable {
      if (weak_alive.expired()) return;
      if (res) {
        if (auto* cur = findOpenFileMut(cid)) {
          cur->dirty = false;
          cur->externally_modified = false;
          cur->meta_failure = FileLoadFailureKind::None;
          cur->meta_failure_msg.clear();
          if (wb) cur->workbook = std::move(wb);
          if (cur->preview_kind == FilePreviewKind::Html && cur->webview_ctrl) {
            cur->webview_ctrl->reload();
          }
        }
      }
      if (on_done) on_done(std::move(res));
    }, el::PostScope::Recompose);
  });
}

void DockWorkbenchState::refreshWorkspaceFilesAsync(ThreadPool& pool,
                                                    std::shared_ptr<agent::IExecutionWorld> world,
                                                    std::stop_token stop,
                                                    PostUiFn post_ui) {
  const uint64_t gen = ++file_scan_gen_;
  std::weak_ptr<bool> weak_alive = alive_token_;
  scanWorkspaceFilesAsync(pool, std::move(world), std::move(stop), std::move(post_ui),
                          [this, weak_alive, gen](std::vector<std::string> files, std::vector<std::wstring> files_w) {
                            if (weak_alive.expired() || file_scan_gen_ != gen) return;
                            workspace_files_cache_ = std::move(files);
                            workspace_files_w_ = std::move(files_w);
                            rebuildWorkspaceLookupIndex();
                            rebuildFileTreeRows();
                          });
}

}  // namespace dsh::ui
