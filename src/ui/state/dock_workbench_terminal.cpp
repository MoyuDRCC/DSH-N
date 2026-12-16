#include "ui/state/dock_workbench_state.h"

#include "base/utf.h"

#include <algorithm>
#include <cstdlib>
#include <cwctype>

#if defined(_WIN32)
#  include <windows.h>
#  include <shellapi.h>
#endif

namespace dsh::ui {

namespace {

constexpr el::Color kBrowserIconColor{0xFF3B82F6u};

std::wstring normalizeBrowserInputUrl(std::wstring_view raw) {
  size_t b = 0;
  size_t e = raw.size();
  while (b < e && std::iswspace(raw[b])) ++b;
  while (e > b && std::iswspace(raw[e - 1])) --e;
  if (b >= e) return {};
  std::wstring s(raw.substr(b, e - b));
  std::wstring low = s;
  std::transform(low.begin(), low.end(), low.begin(),
                 [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
  if (low.find(L"://") != std::wstring::npos || low.starts_with(L"about:") || low.starts_with(L"data:")) {
    return s;
  }
  if (low.starts_with(L"localhost") || low.starts_with(L"127.0.0.1") || low.starts_with(L"[::1]")) {
    return L"http://" + s;
  }
  return L"https://" + s;
}

std::wstring extractUrlHost(std::wstring_view url) {
  const size_t scheme = url.find(L"://");
  if (scheme == std::wstring_view::npos) return {};
  const size_t start = scheme + 3u;
  if (start >= url.size()) return {};
  size_t end = url.find_first_of(L"/?#", start);
  if (end == std::wstring_view::npos) end = url.size();
  std::wstring_view host = url.substr(start, end - start);
  if (const size_t at = host.rfind(L'@'); at != std::wstring_view::npos) {
    host = host.substr(at + 1);
  }
  return std::wstring(host);
}

#if defined(_WIN32)
// 统一探测 Git Bash 可执行文件路径，确保菜单发现与实际启动逻辑一致
std::wstring findGitBashExecutable() {
  std::error_code ec;
  for (const wchar_t* cand : {L"C:\\Program Files\\Git\\bin\\bash.exe",
                              L"C:\\Program Files (x86)\\Git\\bin\\bash.exe"}) {
    if (std::filesystem::exists(cand, ec) && !ec) return cand;
  }
  wchar_t local_app[MAX_PATH]{};
  const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", local_app, MAX_PATH);
  if (len > 0 && len < MAX_PATH) {
    const std::filesystem::path user_git = std::filesystem::path(local_app) / L"Programs" / L"Git" / L"bin" / L"bash.exe";
    if (std::filesystem::exists(user_git, ec) && !ec) return user_git.wstring();
  }
  wchar_t buf[MAX_PATH]{};
  if (SearchPathW(nullptr, L"bash.exe", nullptr, MAX_PATH, buf, nullptr) > 0) {
    return std::wstring(buf);
  }
  return {};
}
#endif

std::wstring resolveShellExecutable(std::wstring_view shell_kind) {
#if defined(_WIN32)
  wchar_t buf[MAX_PATH]{};
  auto searchExe = [&](const wchar_t* exe) -> std::wstring {
    return SearchPathW(nullptr, exe, nullptr, MAX_PATH, buf, nullptr) > 0 ? std::wstring(buf) : std::wstring{};
  };
  if (shell_kind == L"cmd") {
    auto p = searchExe(L"cmd.exe");
    return p.empty() ? L"cmd.exe" : p;
  }
  if (shell_kind == L"git-bash" || shell_kind == L"bash") {
    if (auto p = findGitBashExecutable(); !p.empty()) return p;
  }
  if (shell_kind == L"wsl") {
    if (auto p = searchExe(L"wsl.exe"); !p.empty()) return p;
  }
  if (shell_kind == L"powershell") {
    if (auto p = searchExe(L"powershell.exe"); !p.empty()) return p;
  }
  if (auto p = searchExe(L"pwsh.exe"); !p.empty()) return p;
  if (auto p = searchExe(L"powershell.exe"); !p.empty()) return p;
  return L"cmd.exe";
#else
  if (!shell_kind.empty() && shell_kind[0] == L'/') return std::wstring(shell_kind);
  if (const char* sh = std::getenv("SHELL"); sh && *sh) {
    return utf::utf8ToWide(sh);
  }
  return L"/bin/bash";
#endif
}

}  // namespace

void DockWorkbenchState::spawnPtyForTerminal(TerminalTabState& st, PostUiFn post_ui) {
  closeTerminalHandles(st);
  const uint64_t gen = st.spawn_gen;
  st.killed = false;
  st.exited = false;
  st.restored_missing = false;
  st.exit_code = 0;
  st.started = true;

  const int cols = st.model ? std::max(40, st.model->cols()) : 96;
  const int rows = st.model ? std::max(12, st.model->rows()) : 28;
  const std::wstring cid = st.content_id;
  std::shared_ptr<el::terminal::TerminalModel> tmodel = st.model;
  std::weak_ptr<bool> weak_alive = alive_token_;

  if (!st.ssh_host_id.empty()) {
    if (!remote_pty_spawner_) {
      st.exited = true;
      if (tmodel) tmodel->write("\r\n[SSH service is not available]\r\n");
      return;
    }
    if (tmodel) {
      tmodel->write("[Connecting to SSH host '" + st.ssh_host_id + "'...]\r\n");
      tmodel->setOnData([this, weak_alive, cid](std::string_view bytes) {
        if (weak_alive.expired()) return;
        if (auto* cur = findTerminal(cid); cur && cur->remote_pty && cur->remote_pty->isRunning()) {
          (void)cur->remote_pty->writeInput(bytes);
        }
      });
      tmodel->setOnResize([this, weak_alive, cid](int c, int r) {
        if (weak_alive.expired()) return;
        if (auto* cur = findTerminal(cid); cur && cur->remote_pty && cur->remote_pty->isRunning()) {
          cur->remote_pty->resize(c, r);
        }
      });
    }

    auto on_data = [this, weak_alive, cid, gen, tmodel, post_ui](std::string_view bytes) {
      std::string chunk(bytes);
      post_ui([this, weak_alive, cid, gen, tmodel, data = std::move(chunk)]() {
        if (weak_alive.expired()) return;
        // 校验 spawn_gen，过滤旧 PTY 在重启或强杀后延迟到达的残留输出
        if (auto* cur = findTerminal(cid); cur && cur->spawn_gen == gen && tmodel) {
          tmodel->write(data);
          el::requestRedraw();
        }
      }, el::PostScope::CallbackOnly);
    };
    auto on_exit = [this, weak_alive, cid, gen, tmodel, post_ui](int code) {
      post_ui([this, weak_alive, cid, gen, tmodel, code]() {
        if (weak_alive.expired()) return;
        if (auto* cur = findTerminal(cid); cur && cur->spawn_gen == gen) {
          cur->exited = true;
          cur->exit_code = code;
          if (tmodel) {
            tmodel->write("\r\n[SSH session exited with code " + std::to_string(code) + "]\r\n");
          }
        }
      }, el::PostScope::Recompose);
    };

    remote_pty_spawner_(
        st.ssh_host_id, st.ssh_remote_dir, cols, rows,
        std::move(on_data), std::move(on_exit),
        [this, weak_alive, cid, gen, tmodel, post_ui](Result<std::unique_ptr<agent::IWorldPtySession>> res) {
          auto res_box = std::make_shared<Result<std::unique_ptr<agent::IWorldPtySession>>>(std::move(res));
          post_ui([this, weak_alive, cid, gen, tmodel, res_box]() {
            if (weak_alive.expired()) {
              if (*res_box && res_box->value()) res_box->value()->close();
              return;
            }
            auto* cur = findTerminal(cid);
            if (!cur || cur->spawn_gen != gen) {
              if (*res_box && res_box->value()) res_box->value()->close();
              return;
            }
            if (!*res_box) {
              cur->exited = true;
              if (tmodel) {
                tmodel->write("\r\n[SSH connection failed: " + res_box->error().message + "]\r\n");
              }
              return;
            }
            cur->remote_pty = std::move(res_box->value());
            if (cur->remote_pty && tmodel) {
              cur->remote_pty->resize(std::max(40, tmodel->cols()), std::max(12, tmodel->rows()));
            }
          }, el::PostScope::Recompose);
        });
    return;
  }

  el::terminal::PtyOptions opt;
  opt.command = resolveShellExecutable(st.shell_kind);
  opt.workingDir = st.working_dir;
  opt.cols = cols;
  opt.rows = rows;

  st.pty = el::terminal::PtyProcess::spawn(opt);
  if (!st.pty) {
    st.exited = true;
    if (tmodel) tmodel->write("\r\n[Failed to start shell process]\r\n");
    return;
  }

  st.pty->setOnOutput([this, weak_alive, cid, gen, tmodel, post_ui](std::string_view bytes) {
    std::string chunk(bytes);
    post_ui([this, weak_alive, cid, gen, tmodel, data = std::move(chunk)]() {
      if (weak_alive.expired()) return;
      if (auto* cur = findTerminal(cid); cur && cur->spawn_gen == gen && tmodel) {
        tmodel->write(data);
        el::requestRedraw();
      }
    }, el::PostScope::CallbackOnly);
  });

  st.pty->setOnExit([this, weak_alive, cid, gen, tmodel, post_ui](int code) {
    post_ui([this, weak_alive, cid, gen, tmodel, code]() {
      if (weak_alive.expired()) return;
      if (auto* cur = findTerminal(cid); cur && cur->spawn_gen == gen) {
        cur->exited = true;
        cur->exit_code = code;
        if (tmodel) {
          tmodel->write("\r\n[Process exited with code " + std::to_string(code) + "]\r\n");
        }
      }
    }, el::PostScope::Recompose);
  });

  if (tmodel) {
    tmodel->setOnData([this, weak_alive, cid](std::string_view bytes) {
      if (weak_alive.expired()) return;
      if (auto* cur = findTerminal(cid); cur && cur->pty && cur->pty->isAlive()) {
        cur->pty->write(bytes);
      }
    });
    tmodel->setOnResize([this, weak_alive, cid](int c, int r) {
      if (weak_alive.expired()) return;
      if (auto* cur = findTerminal(cid); cur && cur->pty && cur->pty->isAlive()) {
        cur->pty->resize(c, r);
      }
    });
  }
}

void DockWorkbenchState::ensureTerminalStarted(std::wstring_view content_id,
                                               const std::wstring& fallback_dir,
                                               PostUiFn post_ui) {
  auto* st = findTerminal(content_id);
  if (!st || st->started || st->restored_missing) return;
  if (st->working_dir.empty() && st->ssh_host_id.empty()) st->working_dir = fallback_dir;
  spawnPtyForTerminal(*st, std::move(post_ui));
}

void DockWorkbenchState::restartTerminal(std::wstring_view content_id, PostUiFn post_ui) {
  auto* st = findTerminal(content_id);
  if (!st) return;
  st->killed = false;
  st->restored_missing = false;
  if (st->model) {
    st->model->clearScrollback();
    st->model->reset(false);
  }
  spawnPtyForTerminal(*st, std::move(post_ui));
}

void DockWorkbenchState::clearTerminal(const std::wstring& tab_id) {
  auto* st = findTerminal(tab_id);
  if (!st || !st->model) return;
  st->model->clearScrollback();
  st->model->reset(false);
  el::requestRedraw();
}

void DockWorkbenchState::killTerminal(const std::wstring& tab_id) {
  auto* st = findTerminal(tab_id);
  if (!st) return;
  closeTerminalHandles(*st);
  st->killed = true;
  st->exited = true;
  st->exit_code = -1;
  if (st->model) {
    st->model->write("\r\n[Process terminated]\r\n");
    el::requestRedraw();
  }
}

const std::vector<std::pair<std::string, std::wstring>>& DockWorkbenchState::discoverAvailableShells() const {
  // 进程级静态缓存本机可用 Shell 列表，避免每次渲染或打开菜单重复磁盘/PATH 探测
  static const std::vector<std::pair<std::string, std::wstring>> kShells = [] {
    std::vector<std::pair<std::string, std::wstring>> shells;
#if defined(_WIN32)
    wchar_t buf[MAX_PATH]{};
    auto hasExe = [&](const wchar_t* exe) {
      return SearchPathW(nullptr, exe, nullptr, MAX_PATH, buf, nullptr) > 0;
    };
    if (hasExe(L"pwsh.exe")) shells.emplace_back("pwsh", L"PowerShell 7");
    if (hasExe(L"powershell.exe")) shells.emplace_back("powershell", L"Windows PowerShell");
    if (hasExe(L"cmd.exe")) shells.emplace_back("cmd", L"Command Prompt");
    if (!findGitBashExecutable().empty()) shells.emplace_back("git-bash", L"Git Bash");
    if (hasExe(L"wsl.exe")) shells.emplace_back("wsl", L"WSL");
#else
    std::error_code ec;
    if (std::filesystem::exists("/bin/zsh", ec) && !ec) shells.emplace_back("/bin/zsh", L"zsh");
    if (std::filesystem::exists("/bin/bash", ec) && !ec) shells.emplace_back("/bin/bash", L"bash");
    if (std::filesystem::exists("/bin/sh", ec) && !ec) shells.emplace_back("/bin/sh", L"sh");
#endif
    return shells;
  }();
  return kShells;
}

el::dock::TabId DockWorkbenchState::openBrowserTab(std::wstring initial_url,
                                                   el::dock::PaneId preferred_pane,
                                                   el::dock::TabId replace_tab) {
  if (!dock_model_) return {};
  const std::wstring cid = L"browser-" + std::to_wstring(next_instance_id_++);
  const std::wstring default_title = builtinTitle(L"浏览器", L"Browser");
  BrowserTabState bst;
  bst.tab_key = cid;
  bst.owner_session_id = current_session_key_;
  bst.url = normalizeBrowserInputUrl(initial_url);
  bst.draft_url = bst.url;
  bst.title = default_title;
  bst.controller = el::ui::WebViewController::create();
  if (!bst.url.empty()) {
    bst.controller->navigate(bst.url);
  }
  browsers_[cid] = std::move(bst);

  if (!replace_tab.valid()) replace_tab = findActiveGuideInPane(preferred_pane);
  el::dock::TabId tid;
  if (replace_tab.valid()) {
    tid = dock_model_->replaceTab(replace_tab, L"browser", cid, default_title, L"globe",
                                  kBrowserIconColor, true, true);
  } else {
    tid = dock_model_->openContent(L"browser", cid, default_title, L"globe", true, true,
                                   preferred_pane, true, kBrowserIconColor);
  }
  syncClosableStates();
  persistCurrentSessionLayout();
  return tid;
}

std::vector<DockWorkbenchState::SessionBrowserRef> DockWorkbenchState::listSessionBrowsers(
    std::string_view session_id) {
  std::vector<SessionBrowserRef> out;
  const std::string key = session_id.empty() ? "__draft__" : std::string(session_id);
  std::shared_ptr<el::dock::DockModel> model;
  if (key == current_session_key_) {
    model = dock_model_;
  } else if (auto it = session_surfaces_.find(key); it != session_surfaces_.end() && it->second) {
    model = it->second->model;
  }
  if (!model) return out;

  el::dock::TabId focused_active_tid;
  if (const auto* focused = model->findPane(model->state().focusedPane)) {
    focused_active_tid = focused->activeTab;
  }
  bool has_focused_browser = false;
  for (const auto& tid : model->allTabsOrdered()) {
    const auto* t = model->findTab(tid);
    if (!t || t->kind != L"browser") continue;
    auto bit = browsers_.find(t->contentId);
    if (bit == browsers_.end()) continue;
    const bool is_focused_active = (t->id == focused_active_tid);
    if (is_focused_active) has_focused_browser = true;
    out.push_back(SessionBrowserRef{t->contentId, is_focused_active, &bit->second});
  }
  // 若聚焦分栏当前不是浏览器，则回退标记首个可见分栏中的活跃浏览器页签，保证最多仅一个 active
  if (!has_focused_browser) {
    for (auto& ref : out) {
      const auto tid = model->findContentTab(L"browser", ref.content_id);
      if (const auto* pane = model->findPane(model->ownerPaneOf(tid)); pane && pane->activeTab == tid) {
        ref.active = true;
        break;
      }
    }
  }
  return out;
}

BrowserTabState* DockWorkbenchState::ensureSessionBrowser(std::string_view session_id,
                                                          std::wstring_view preferred_content_id,
                                                          bool create_new,
                                                          std::wstring initial_url,
                                                          bool* out_newly_opened) {
  if (out_newly_opened) *out_newly_opened = false;
  const std::string key = session_id.empty() ? "__draft__" : std::string(session_id);
  auto model = ensureSessionModel(key);
  if (!model) return nullptr;

  if (!create_new) {
    if (!preferred_content_id.empty()) {
      auto bit = browsers_.find(std::wstring(preferred_content_id));
      const auto tid = model->findContentTab(L"browser", preferred_content_id);
      if (bit != browsers_.end() && tid.valid()) {
        model->activateTab(tid);
        return &bit->second;
      }
    } else {
      auto existing = listSessionBrowsers(key);
      for (const auto& ref : existing) {
        if (ref.active && ref.state) return ref.state;
      }
      if (!existing.empty() && existing.back().state) {
        if (const auto tid = model->findContentTab(L"browser", existing.back().content_id); tid.valid()) {
          model->activateTab(tid);
        }
        return existing.back().state;
      }
    }
  }

  // 在目标会话自身的 DockModel 中新建独立浏览器标签页，绝不影响其他会话的工作台布局
  const std::wstring cid = L"browser-" + std::to_wstring(next_instance_id_++);
  const std::wstring default_title = builtinTitle(L"浏览器", L"Browser");
  BrowserTabState bst;
  bst.tab_key = cid;
  bst.owner_session_id = key;
  bst.url = normalizeBrowserInputUrl(initial_url);
  bst.draft_url = bst.url;
  bst.title = default_title;
  bst.controller = el::ui::WebViewController::create();
  if (!bst.url.empty()) {
    bst.controller->navigate(bst.url);
  }
  auto [ins_it, _] = browsers_.emplace(cid, std::move(bst));

  // 若目标会话首格为「开始」引导页，直接原地替换
  el::dock::TabId replace_tid;
  if (const auto* focused = model->findPane(model->state().focusedPane)) {
    if (const auto* tab = model->findTab(focused->activeTab); tab && tab->kind == L"guide") {
      replace_tid = tab->id;
    }
  }
  if (replace_tid.valid()) {
    model->replaceTab(replace_tid, L"browser", cid, default_title, L"globe", kBrowserIconColor, true, true);
  } else {
    model->openContent(L"browser", cid, default_title, L"globe", true, true, {}, true, kBrowserIconColor);
  }
  if (key == current_session_key_) {
    syncClosableStates();
    persistCurrentSessionLayout();
  } else if (auto it = session_surfaces_.find(key); it != session_surfaces_.end() && it->second) {
    saveSessionSurfaceToDisk(key, *it->second);
  }
  if (out_newly_opened) *out_newly_opened = true;
  return &ins_it->second;
}

BrowserTabState* DockWorkbenchState::openPopupSessionBrowser(std::string_view session_id,
                                                             std::wstring_view opener_content_id,
                                                             std::wstring initial_url) {
  const std::string key = session_id.empty() ? "__draft__" : std::string(session_id);
  auto model = ensureSessionModel(key);
  if (!model) return nullptr;

  // 优先在发起新窗口请求的来源浏览器所在分栏打开新标签页，保持分栏阅读连续性
  el::dock::PaneId preferred_pane{};
  if (!opener_content_id.empty()) {
    if (const auto opener_tid = model->findContentTab(L"browser", opener_content_id); opener_tid.valid()) {
      preferred_pane = model->ownerPaneOf(opener_tid);
    }
  }

  const std::wstring cid = L"browser-" + std::to_wstring(next_instance_id_++);
  const std::wstring normalized = normalizeBrowserInputUrl(initial_url);
  const std::wstring effective_url = normalized.empty() ? L"about:blank" : normalized;
  std::wstring initial_title = builtinTitle(L"浏览器", L"Browser");
  if (effective_url != L"about:blank") {
    if (const std::wstring host = extractUrlHost(effective_url); !host.empty()) {
      initial_title = host;
    }
  }

  // 不主动调用 controller->navigate，由 WebView2 put_NewWindow 原生接管以保留 opener/POST/空白页脚本上下文
  BrowserTabState bst;
  bst.tab_key = cid;
  bst.owner_session_id = key;
  bst.url = effective_url;
  bst.draft_url = (effective_url == L"about:blank") ? std::wstring{} : effective_url;
  bst.title = initial_title;
  bst.controller = el::ui::WebViewController::create();
  auto [ins_it, _] = browsers_.emplace(cid, std::move(bst));

  model->openContent(L"browser", cid, initial_title, L"globe", true, true, preferred_pane, true, kBrowserIconColor);
  if (key == current_session_key_) {
    syncClosableStates();
    persistCurrentSessionLayout();
  } else if (auto it = session_surfaces_.find(key); it != session_surfaces_.end() && it->second) {
    saveSessionSurfaceToDisk(key, *it->second);
  }
  return &ins_it->second;
}

BrowserTabState* DockWorkbenchState::selectSessionBrowser(std::string_view session_id,
                                                          std::wstring_view content_id) {
  const std::string key = session_id.empty() ? "__draft__" : std::string(session_id);
  auto model = ensureSessionModel(key);
  if (!model) return nullptr;
  const auto tid = model->findContentTab(L"browser", content_id);
  if (!tid.valid()) return nullptr;
  if (key == current_session_key_) flashIfAlreadyVisible(*model, tid);
  model->activateTab(tid);
  return findBrowser(content_id);
}

bool DockWorkbenchState::closeSessionBrowser(std::string_view session_id, std::wstring_view content_id) {
  const std::string key = session_id.empty() ? "__draft__" : std::string(session_id);
  std::shared_ptr<SessionDockSurface> surf;
  if (key == current_session_key_) {
    surf = current_surface_;
  } else if (auto it = session_surfaces_.find(key); it != session_surfaces_.end()) {
    surf = it->second;
  }
  std::shared_ptr<el::dock::DockModel> model = surf ? surf->model : nullptr;
  bool closed = false;
  if (model) {
    if (const auto tid = model->findContentTab(L"browser", content_id); tid.valid()) {
      model->closeTab(tid);
      closed = true;
      // 停靠区最后一个标签关闭后自动收起右侧栏并退出全屏，对齐原版行为
      if (countDockedTabs(*model) == 0 && surf) {
        surf->expanded = false;
        surf->fullscreen = false;
      }
      if (key == current_session_key_) {
        syncClosableStates();
        persistCurrentSessionLayout();
      } else if (surf) {
        saveSessionSurfaceToDisk(key, *surf);
      }
    }
  }
  if (!isContentReferencedInAnySession(L"browser", content_id)) {
    if (auto bit = browsers_.find(std::wstring(content_id)); bit != browsers_.end()) {
      if (bit->second.controller) bit->second.controller->destroyHost();
      browsers_.erase(bit);
      closed = true;
    }
  }
  return closed;
}

void DockWorkbenchState::disposeSessionBrowsers(std::string_view session_id) {
  if (session_id.empty()) return;
  const std::string key(session_id);
  std::vector<std::wstring> to_close;
  for (const auto& [cid, b] : browsers_) {
    if (b.owner_session_id == key) to_close.push_back(cid);
  }
  for (const auto& cid : to_close) {
    closeSessionBrowser(key, cid);
  }
}

void DockWorkbenchState::closeAllBrowsers() {
  for (auto& [_, b] : browsers_) {
    if (b.controller) b.controller->destroyHost();
  }
  browsers_.clear();
  for (auto& [_, ft] : open_files_) {
    if (ft.webview_ctrl) ft.webview_ctrl->destroyHost();
  }
}

void DockWorkbenchState::setBrowserDraft(std::wstring_view content_id, std::wstring draft) {
  if (auto* b = findBrowser(content_id)) {
    b->draft_url = std::move(draft);
  }
}

void DockWorkbenchState::setBrowserAddressFocused(std::wstring_view content_id, bool focused) {
  if (auto* b = findBrowser(content_id)) {
    b->address_focused = focused;
    if (!focused && b->draft_url.empty() && !b->url.empty()) {
      b->draft_url = b->url;
    }
  }
}

void DockWorkbenchState::navigateBrowser(std::wstring_view content_id, std::wstring raw_url) {
  auto* b = findBrowser(content_id);
  if (!b) return;
  const std::wstring target = normalizeBrowserInputUrl(raw_url);
  if (target.empty()) return;
  b->needs_restore = false;
  b->load_error.clear();
  b->url = target;
  b->draft_url = target;
  if (!b->controller) b->controller = el::ui::WebViewController::create();
  if (b->controller) b->controller->navigate(target);
  persistSessionLayout(b->owner_session_id);
}

void DockWorkbenchState::restoreBrowserTab(std::wstring_view content_id) {
  auto* b = findBrowser(content_id);
  if (!b) return;
  b->needs_restore = false;
  b->load_error.clear();
  if (!b->controller) b->controller = el::ui::WebViewController::create();
  const std::wstring target = !b->url.empty() ? b->url : normalizeBrowserInputUrl(b->draft_url);
  if (!target.empty() && b->controller) {
    b->controller->navigate(target);
  }
}

void DockWorkbenchState::updateBrowserMeta(std::wstring_view content_id,
                                           const std::wstring* url,
                                           const std::wstring* title,
                                           const bool* can_back,
                                           const bool* can_forward,
                                           const bool* loading) {
  auto* b = findBrowser(content_id);
  if (!b) return;
  if (url && !url->empty() && *url != L"about:blank") {
    b->url = *url;
    if (!b->address_focused) {
      b->draft_url = *url;
    }
  }
  std::shared_ptr<el::dock::DockModel> target_model = dock_model_;
  if (!b->owner_session_id.empty() && b->owner_session_id != current_session_key_) {
    if (auto mit = session_surfaces_.find(b->owner_session_id); mit != session_surfaces_.end() && mit->second) {
      target_model = mit->second->model;
    }
  }
  if (title && !title->empty()) {
    b->title = *title;
    if (target_model) {
      const auto tid = target_model->findContentTab(L"browser", content_id);
      if (tid.valid()) target_model->updateTabMeta(tid, *title);
    }
  } else if (!b->url.empty() &&
             ((title && title->empty()) ||
              (url && !url->empty() && (b->title == L"浏览器" || b->title == L"Browser")))) {
    // 页面 <title> 为空时回退显示 URL 主机名，避免标签长期停留在通用占位名
    const std::wstring host = extractUrlHost(b->url);
    if (!host.empty()) {
      b->title = host;
      if (target_model) {
        const auto tid = target_model->findContentTab(L"browser", content_id);
        if (tid.valid()) target_model->updateTabMeta(tid, host);
      }
    }
  }
  if (can_back) b->can_go_back = *can_back;
  if (can_forward) b->can_go_forward = *can_forward;
  if (loading) b->loading = *loading;
}

void DockWorkbenchState::openExternal(std::wstring_view path_or_url) {
  if (path_or_url.empty()) return;
#if defined(_WIN32)
  std::wstring target(path_or_url);
  ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#endif
}

}  // namespace dsh::ui
