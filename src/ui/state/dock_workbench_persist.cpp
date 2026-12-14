#include "ui/state/dock_workbench_state.h"

#include "base/utf.h"
#include "compat/paths.h"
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

// 大小写不敏感的自然数字排序（如 file2 排在 file10 之前）
struct NaturalLessW {
  bool operator()(std::wstring_view a, std::wstring_view b) const noexcept {
    size_t i = 0;
    size_t j = 0;
    while (i < a.size() && j < b.size()) {
      const bool da = (a[i] >= L'0' && a[i] <= L'9');
      const bool db = (b[j] >= L'0' && b[j] <= L'9');
      if (da && db) {
        const size_t i0 = i;
        const size_t j0 = j;
        while (i < a.size() && a[i] == L'0') ++i;
        while (j < b.size() && b[j] == L'0') ++j;
        size_t i1 = i;
        size_t j1 = j;
        while (i1 < a.size() && a[i1] >= L'0' && a[i1] <= L'9') ++i1;
        while (j1 < b.size() && b[j1] >= L'0' && b[j1] <= L'9') ++j1;
        const size_t len_a = i1 - i;
        const size_t len_b = j1 - j;
        if (len_a != len_b) return len_a < len_b;
        for (size_t k = 0; k < len_a; ++k) {
          if (a[i + k] != b[j + k]) return a[i + k] < b[j + k];
        }
        if ((i - i0) != (j - j0)) return (i - i0) < (j - j0);
        i = i1;
        j = j1;
        continue;
      }
      const wchar_t ca = static_cast<wchar_t>(std::towlower(a[i]));
      const wchar_t cb = static_cast<wchar_t>(std::towlower(b[j]));
      if (ca != cb) return ca < cb;
      ++i;
      ++j;
    }
    if (a.size() != b.size()) return a.size() < b.size();
    return a < b;
  }
};

bool isHiddenSegment(std::wstring_view path) {
  size_t start = 0;
  while (start < path.size()) {
    const size_t slash = path.find(L'/', start);
    const size_t end = (slash == std::wstring_view::npos) ? path.size() : slash;
    if (end > start && path[start] == L'.') return true;
    if (slash == std::wstring_view::npos) break;
    start = slash + 1;
  }
  return false;
}

bool containsCiW(std::wstring_view hay, std::wstring_view ndl) {
  if (ndl.empty()) return true;
  auto it = std::search(hay.begin(), hay.end(), ndl.begin(), ndl.end(),
                        [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); });
  return it != hay.end();
}

// 简单大小写不敏感通配符匹配（支持 * 与 ?）
bool wildcardMatchCi(std::wstring_view pat, std::wstring_view str) {
  size_t pi = 0;
  size_t si = 0;
  size_t star_p = std::wstring_view::npos;
  size_t star_s = 0;
  while (si < str.size()) {
    if (pi < pat.size() && (pat[pi] == L'?' || std::towlower(pat[pi]) == std::towlower(str[si]))) {
      ++pi;
      ++si;
    } else if (pi < pat.size() && pat[pi] == L'*') {
      star_p = pi++;
      star_s = si;
    } else if (star_p != std::wstring_view::npos) {
      pi = star_p + 1;
      si = ++star_s;
    } else {
      return false;
    }
  }
  while (pi < pat.size() && pat[pi] == L'*') ++pi;
  return pi == pat.size();
}

bool matchRuleAgainstPath(std::wstring_view raw_pattern, std::wstring_view norm_path) {
  size_t b = 0;
  size_t e = raw_pattern.size();
  while (b < e && std::iswspace(raw_pattern[b])) ++b;
  while (e > b && std::iswspace(raw_pattern[e - 1])) --e;
  if (b >= e) return false;

  std::wstring pat(raw_pattern.substr(b, e - b));
  for (wchar_t& c : pat) {
    if (c == L'\\') c = L'/';
  }
  while (pat.starts_with(L"./")) pat.erase(0, 2);
  while (pat.size() > 1 && pat.back() == L'/') pat.pop_back();
  if (pat.empty()) return false;

  const bool has_glob = (pat.find(L'*') != std::wstring::npos || pat.find(L'?') != std::wstring::npos);
  const bool has_slash = (pat.find(L'/') != std::wstring::npos);

  if (has_slash) {
    if (has_glob) {
      return wildcardMatchCi(pat, norm_path);
    }
    if (norm_path.size() >= pat.size()) {
      const bool prefix_match = std::equal(pat.begin(), pat.end(), norm_path.begin(),
                                           [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); });
      if (prefix_match && (norm_path.size() == pat.size() || norm_path[pat.size()] == L'/')) {
        return true;
      }
    }
    return false;
  }

  // 逐段匹配目录或文件名（如 node_modules、*.log、build）
  size_t start = 0;
  while (start < norm_path.size()) {
    const size_t slash = norm_path.find(L'/', start);
    const std::wstring_view seg =
        (slash == std::wstring_view::npos) ? norm_path.substr(start) : norm_path.substr(start, slash - start);
    if (has_glob) {
      if (wildcardMatchCi(pat, seg)) return true;
    } else if (seg.size() == pat.size() &&
               std::equal(pat.begin(), pat.end(), seg.begin(),
                          [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); })) {
      return true;
    }
    if (slash == std::wstring_view::npos) break;
    start = slash + 1;
  }
  return false;
}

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
  saveSessionSurfaceToDisk(current_session_key_, *current_surface_);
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

  nlohmann::json browsers_j = nlohmann::json::object();
  nlohmann::json terminals_j = nlohmann::json::object();
  for (const auto& [_, tab] : surf.model->state().tabs) {
    if (tab.kind == L"browser") {
      if (const auto* b = findBrowser(tab.contentId)) {
        browsers_j[utf::wideToUtf8(tab.contentId)] = {
            {"url", utf::wideToUtf8(b->url)},
            {"title", utf::wideToUtf8(b->title)},
        };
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
      bst.controller = el::ui::WebViewController::create();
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
      st->model = std::make_shared<el::terminal::TerminalModel>();
      terminals_.emplace(cid, std::move(st));
    }
  }

  hydrateRestoredTabs(sid, *out_surf.model);

  // 过滤瞬态/失效标签后若停靠区为空，确保收起且退出全屏
  if (countDockedTabs(*out_surf.model) == 0) {
    out_surf.expanded = false;
    out_surf.fullscreen = false;
  }
  return true;
}

void DockWorkbenchState::hydrateRestoredTabs(const std::string& session_id, el::dock::DockModel& model) {
  std::vector<el::dock::TabId> to_close;
  for (const auto& tid : model.allTabsOrdered()) {
    const auto* tab = model.findTab(tid);
    if (!tab) continue;
    if (tab->kind == L"compaction" || tab->kind == L"turn_diff") {
      // 瞬态审查/压缩摘要标签不跨进程持久化
      to_close.push_back(tid);
    } else if (tab->kind == L"file") {
      if (!open_files_.contains(tab->contentId)) {
        std::filesystem::path fp(tab->contentId);
        std::error_code ec;
        if (fp.is_absolute() && std::filesystem::is_regular_file(compat::toNativeLongPath(fp), ec) && !ec) {
          if (auto loaded = loadLocalReadOnlyFileTab(fp); loaded) {
            OpenFileTab ft = std::move(*loaded);
            ft.read_only = false;  // 保存时仍由 ExecutionWorld 沙箱裁决权限
            if (!ft.controller) ft.controller = el::ui::CodeEditorController::create();
            if (ft.preview_kind == FilePreviewKind::Html && !ft.webview_ctrl) {
              ft.webview_ctrl = el::ui::WebViewController::create();
            }
            open_files_.emplace(tab->contentId, std::move(ft));
          } else {
            to_close.push_back(tid);
          }
        } else {
          to_close.push_back(tid);
        }
      }
    } else if (tab->kind == L"browser") {
      if (!browsers_.contains(tab->contentId)) {
        BrowserTabState bst;
        bst.tab_key = tab->contentId;
        bst.owner_session_id = session_id;
        bst.title = tab->title.empty() ? builtinTitle(L"浏览器", L"Browser") : tab->title;
        bst.controller = el::ui::WebViewController::create();
        browsers_.emplace(tab->contentId, std::move(bst));
      }
    } else if (tab->kind == L"terminal") {
      if (!terminals_.contains(tab->contentId)) {
        auto st = std::make_unique<TerminalTabState>();
        st->content_id = tab->contentId;
        st->shell_kind = preferred_shell_;
        st->restored_missing = true;
        st->exited = true;
        st->model = std::make_shared<el::terminal::TerminalModel>();
        terminals_.emplace(tab->contentId, std::move(st));
      }
    }
  }
  for (el::dock::TabId tid : to_close) {
    model.closeTab(tid);
  }
}

bool DockWorkbenchState::matchesExclusionRules(std::wstring_view rel_path) const {
  if (respect_gitignore_) {
    static constexpr std::wstring_view kDefaultIgnored[] = {
        L".git", L"node_modules", L"__pycache__", L".DS_Store",
    };
    for (std::wstring_view pat : kDefaultIgnored) {
      if (matchRuleAgainstPath(pat, rel_path)) return true;
    }
  }
  for (const auto& rule : exclusion_rules_) {
    if (rule.enabled && matchRuleAgainstPath(rule.pattern, rel_path)) {
      return true;
    }
  }
  return false;
}

std::vector<FileTreeRow> DockWorkbenchState::buildVisibleFileTreeRows(std::wstring_view query,
                                                                      size_t* out_match_count,
                                                                      bool* out_hidden_left_out,
                                                                      bool* out_excluded_left_out) const {
  std::vector<FileTreeRow> rows;
  if (out_match_count) *out_match_count = 0;
  if (out_hidden_left_out) *out_hidden_left_out = false;
  if (out_excluded_left_out) *out_excluded_left_out = false;

  if (!query.empty()) {
    for (const auto& raw_f : workspace_files_w_) {
      std::wstring norm = raw_f;
      for (wchar_t& c : norm) {
        if (c == L'\\') c = L'/';
      }
      if (!containsCiW(norm, query)) continue;
      if (!show_hidden_files_ && isHiddenSegment(norm)) {
        if (out_hidden_left_out) *out_hidden_left_out = true;
        continue;
      }
      if (matchesExclusionRules(norm)) {
        if (out_excluded_left_out) *out_excluded_left_out = true;
        continue;
      }
      rows.push_back({norm, norm, 0, false, false});
    }
    std::sort(rows.begin(), rows.end(),
              [](const FileTreeRow& a, const FileTreeRow& b) { return NaturalLessW{}(a.rel_path, b.rel_path); });
    if (out_match_count) *out_match_count = rows.size();
    return rows;
  }

  struct TreeNode {
    std::wstring rel_path;
    std::wstring name;
    bool is_dir = false;
    std::map<std::wstring, TreeNode, NaturalLessW> children;
  };
  TreeNode root;
  root.is_dir = true;

  for (const auto& raw_path : workspace_files_w_) {
    std::wstring norm = raw_path;
    for (wchar_t& c : norm) {
      if (c == L'\\') c = L'/';
    }
    if (!show_hidden_files_ && isHiddenSegment(norm)) {
      if (out_hidden_left_out) *out_hidden_left_out = true;
      continue;
    }
    if (matchesExclusionRules(norm)) {
      if (out_excluded_left_out) *out_excluded_left_out = true;
      continue;
    }
    TreeNode* cur = &root;
    std::wstring acc;
    size_t start = 0;
    while (start < norm.size()) {
      const size_t slash = norm.find(L'/', start);
      const bool has_more = (slash != std::wstring::npos);
      std::wstring part = has_more ? norm.substr(start, slash - start) : norm.substr(start);
      start = has_more ? (slash + 1) : norm.size();
      if (part.empty()) continue;
      if (!acc.empty()) acc.push_back(L'/');
      acc += part;
      auto& child = cur->children[part];
      if (child.name.empty()) {
        child.name = part;
        child.rel_path = acc;
        child.is_dir = has_more;
      } else if (has_more) {
        child.is_dir = true;
      }
      cur = &child;
    }
  }

  std::function<void(const TreeNode&, int)> emitNode = [&](const TreeNode& node, int depth) {
    for (const auto& [_, ch] : node.children) {
      if (!ch.is_dir) continue;
      const bool exp = expanded_dirs_.contains(ch.rel_path) ? expanded_dirs_.at(ch.rel_path) : false;
      rows.push_back({ch.rel_path, ch.name, depth, true, exp});
      if (exp) emitNode(ch, depth + 1);
    }
    for (const auto& [_, ch] : node.children) {
      if (ch.is_dir) continue;
      rows.push_back({ch.rel_path, ch.name, depth, false, false});
    }
  };
  emitNode(root, 0);
  if (out_match_count) *out_match_count = rows.size();
  return rows;
}

bool DockWorkbenchState::pollLocalOpenFilesExternalChanges() {
  bool any_newly_modified = false;
  for (auto& [_, tab] : open_files_) {
    if (tab.disk_mtime_ns == 0 || tab.local_preview_path != tab.path) continue;
    std::error_code ec;
    const auto native_p = compat::toNativeLongPath(std::filesystem::path(tab.path));
    const auto wt = std::filesystem::last_write_time(native_p, ec);
    if (ec) continue;
    const int64_t cur_mtime = wt.time_since_epoch().count();
    const uint64_t cur_sz = std::filesystem::file_size(native_p, ec);
    if (ec) continue;
    if (cur_mtime != tab.disk_mtime_ns || cur_sz != tab.disk_size) {
      if (!tab.externally_modified) {
        tab.externally_modified = true;
        any_newly_modified = true;
      }
    }
  }
  return any_newly_modified;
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

  if (!world->isRemote()) {
    auto rp = world->resolveWorldPath(p_utf8, false);
    if (!rp) {
      std::filesystem::path raw_fs(req_w);
      if (raw_fs.is_absolute()) {
        std::error_code ec;
        std::filesystem::path canon = std::filesystem::weakly_canonical(raw_fs, ec);
        if (ec) canon = raw_fs.lexically_normal();
        const auto native_p = compat::toNativeLongPath(canon);
        if (std::filesystem::exists(native_p, ec) && !ec) {
          if (std::filesystem::is_directory(native_p, ec) && !ec) {
            openExternal(canon.wstring());
            if (on_done) on_done(Result<void>::success());
            return;
          }
          if (std::filesystem::is_regular_file(native_p, ec) && !ec) {
            const std::wstring key = canon.wstring();
            std::wstring title = extractFileLeafName(key);
            if (title.empty()) title = key;
            if (open_files_.contains(key)) {
              activateLoadedFileTab(key, title, std::nullopt, flash_line, preferred_pane, replace_tab);
              if (on_done) on_done(Result<void>::success());
              return;
            }
            // Office 文档转换（LibreOffice headless）与大型二进制预览卸载到后台线程池，避免阻塞 UI 线程
            if (detectFilePreviewKind(key) == FilePreviewKind::OfficePdf && post_ui) {
              const std::filesystem::path cache_dir = cache_root_;
              std::weak_ptr<bool> weak_alive = alive_token_;
              pool.post([this, weak_alive, canon, cache_dir, key, title, flash_line, preferred_pane,
                         replace_tab, post_ui = std::move(post_ui), on_done = std::move(on_done)]() mutable {
                auto loaded = loadLocalReadOnlyFileTab(canon, cache_dir);
                post_ui([this, weak_alive, key, title, flash_line, preferred_pane, replace_tab,
                         loaded = std::move(loaded), on_done = std::move(on_done)]() mutable {
                  if (weak_alive.expired()) return;
                  if (!loaded) {
                    if (on_done) on_done(loaded.error());
                    return;
                  }
                  activateLoadedFileTab(key, title, std::move(loaded.value()), flash_line,
                                        preferred_pane, replace_tab);
                  if (on_done) on_done(Result<void>::success());
                }, el::PostScope::Recompose);
              });
              return;
            }
            auto loaded = loadLocalReadOnlyFileTab(canon, cache_root_);
            if (!loaded) {
              if (on_done) on_done(loaded.error());
              return;
            }
            activateLoadedFileTab(key, title, std::move(loaded.value()), flash_line,
                                  preferred_pane, replace_tab);
            if (on_done) on_done(Result<void>::success());
            return;
          }
        }
      }
      if (on_done) on_done(rp.error());
      return;
    }
    const std::wstring key = utf::utf8ToWide(*rp);
    {
      std::error_code ec;
      const auto native_k = compat::toNativeLongPath(std::filesystem::path(key));
      if (std::filesystem::is_directory(native_k, ec) && !ec) {
        const std::string rel_u8 = stripWorkspacePrefixUtf8(*rp, world->workspaceRoot());
        revealWorkspaceDirInFilesTab(utf::utf8ToWide(rel_u8));
        if (on_done) on_done(Result<void>::success());
        return;
      }
    }
    std::wstring title = extractFileLeafName(key);
    if (title.empty()) title = key;
    if (open_files_.contains(key)) {
      activateLoadedFileTab(key, title, std::nullopt, flash_line, preferred_pane, replace_tab);
      if (on_done) on_done(Result<void>::success());
      return;
    }
    // 本地 Office 文档需要调用外部 LibreOffice 转换，必须异步在后台线程池执行
    if (detectFilePreviewKind(key) == FilePreviewKind::OfficePdf && post_ui) {
      const std::filesystem::path cache_dir = cache_root_;
      std::weak_ptr<bool> weak_alive = alive_token_;
      pool.post([this, weak_alive, world = std::move(world), cache_dir, req_w, key, title,
                 flash_line, preferred_pane, replace_tab, post_ui = std::move(post_ui),
                 on_done = std::move(on_done)]() mutable {
        auto loaded = loadNewWorkspaceFileTab(*world, cache_dir, req_w, key);
        post_ui([this, weak_alive, key, title, flash_line, preferred_pane, replace_tab,
                 loaded = std::move(loaded), on_done = std::move(on_done)]() mutable {
          if (weak_alive.expired()) return;
          if (!loaded) {
            if (on_done) on_done(loaded.error());
            return;
          }
          activateLoadedFileTab(key, title, std::move(loaded.value()), flash_line,
                                preferred_pane, replace_tab);
          if (on_done) on_done(Result<void>::success());
        }, el::PostScope::Recompose);
      });
      return;
    }
    auto loaded = loadNewWorkspaceFileTab(*world, cache_root_, req_w, key);
    if (!loaded) {
      if (on_done) on_done(loaded.error());
      return;
    }
    activateLoadedFileTab(key, title, std::move(loaded.value()), flash_line,
                          preferred_pane, replace_tab);
    if (on_done) on_done(Result<void>::success());
    return;
  }

  if (auto rp = world->resolveWorldPath(p_utf8, false); rp) {
    const std::wstring fast_key = utf::utf8ToWide(*rp);
    if (open_files_.contains(fast_key)) {
      std::wstring title = extractFileLeafName(fast_key);
      if (title.empty()) title = fast_key;
      activateLoadedFileTab(fast_key, title, std::nullopt, flash_line, preferred_pane, replace_tab);
      if (on_done) on_done(Result<void>::success());
      return;
    }
  }

  const std::filesystem::path cache_dir = cache_root_;
  std::weak_ptr<bool> weak_alive = alive_token_;
  pool.post([this, weak_alive, world = std::move(world), cache_dir, req_w, p_utf8,
             flash_line, preferred_pane, replace_tab, post_ui = std::move(post_ui),
             on_done = std::move(on_done)]() mutable {
    std::wstring prelim_key = req_w;
    if (auto rp_pre = world->resolveWorldPath(p_utf8, false); rp_pre) {
      prelim_key = utf::utf8ToWide(*rp_pre);
    }
    auto loaded = loadNewWorkspaceFileTab(*world, cache_dir, req_w, prelim_key);
    std::wstring key = prelim_key;
    if (auto rp_post = world->resolveWorldPath(p_utf8, false); rp_post) {
      key = utf::utf8ToWide(*rp_post);
      if (loaded) loaded->path = key;
    }
    std::wstring title = extractFileLeafName(key);
    if (title.empty()) title = key;
    if (!post_ui) return;
    post_ui([this, weak_alive, key, title, flash_line, preferred_pane, replace_tab,
             loaded = std::move(loaded), on_done = std::move(on_done)]() mutable {
      if (weak_alive.expired()) return;
      if (!loaded) {
        if (on_done) on_done(loaded.error());
        return;
      }
      activateLoadedFileTab(key, title, std::move(loaded.value()), flash_line,
                            preferred_pane, replace_tab);
      if (on_done) on_done(Result<void>::success());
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

  if (!world->isRemote()) {
    auto res = reloadOpenFileTab(*world, cache_root_, it->second);
    if (res && it->second.preview_kind == FilePreviewKind::Html &&
        it->second.preview_mode && it->second.webview_ctrl) {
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
  const std::filesystem::path cache_dir = cache_root_;
  std::weak_ptr<bool> weak_alive = alive_token_;

  pool.post([this, weak_alive, world = std::move(world), cache_dir, cid, snap = std::move(snap),
             post_ui = std::move(post_ui), on_done = std::move(on_done)]() mutable {
    auto res = reloadOpenFileTab(*world, cache_dir, snap);
    if (!post_ui) return;
    post_ui([this, weak_alive, cid, snap = std::move(snap), res = std::move(res),
             on_done = std::move(on_done)]() mutable {
      if (weak_alive.expired()) return;
      if (res) {
        if (auto* cur = findOpenFileMut(cid)) {
          cur->content = std::move(snap.content);
          cur->local_preview_path = std::move(snap.local_preview_path);
          cur->file_url = std::move(snap.file_url);
          cur->pdf_doc = std::move(snap.pdf_doc);
          cur->workbook = std::move(snap.workbook);
          cur->truncated = snap.truncated;
          cur->total_bytes = snap.total_bytes;
          cur->dirty = false;
          cur->externally_modified = false;
          ++cur->reload_rev;
          if (cur->preview_kind == FilePreviewKind::Html && cur->preview_mode && cur->webview_ctrl) {
            cur->webview_ctrl->reload();
          }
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
