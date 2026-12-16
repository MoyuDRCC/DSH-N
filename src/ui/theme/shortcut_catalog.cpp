#include "ui/theme/shortcut_catalog.h"

#include "ui/state/app_controller.h"
#include "ui/state/connectors_controller.h"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace dsh::ui {

namespace {

std::string keyNameFromVk(int vk) {
  if (vk >= el::Key::kA && vk <= el::Key::kZ) return std::string(1, static_cast<char>(vk));
  if (vk >= el::Key::k0 && vk <= el::Key::k9) return std::string(1, static_cast<char>(vk));
  if (vk >= el::Key::kF1 && vk <= el::Key::kF12) return "F" + std::to_string(vk - el::Key::kF1 + 1);
  switch (vk) {
    case el::Key::kEnter: return "Enter";
    case el::Key::kEscape: return "Esc";
    case el::Key::kTab: return "Tab";
    case el::Key::kSpace: return "Space";
    case el::Key::kBack: return "Backspace";
    case el::Key::kDelete: return "Delete";
    case el::Key::kInsert: return "Insert";
    case el::Key::kHome: return "Home";
    case el::Key::kEnd: return "End";
    case el::Key::kPageUp: return "PageUp";
    case el::Key::kPageDown: return "PageDown";
    case el::Key::kLeft: return "Left";
    case el::Key::kRight: return "Right";
    case el::Key::kUp: return "Up";
    case el::Key::kDown: return "Down";
    case el::Key::kOemComma: return ",";
    case el::Key::kOemPeriod: return ".";
    case el::Key::kOemSlash: return "/";
    case el::Key::kOemBacktick: return "`";
    case el::Key::kOemBackslash: return "\\";
    case el::Key::kOemSemicolon: return ";";
    case el::Key::kOemQuote: return "'";
    case el::Key::kOemLBracket: return "[";
    case el::Key::kOemRBracket: return "]";
    case el::Key::kPlus: return "=";
    case el::Key::kMinus: return "-";
    default: return vk > 0 ? ("VK_" + std::to_string(vk)) : "";
  }
}

int vkFromKeyName(std::string_view token) {
  if (token.empty()) return 0;
  if (token.size() == 1) {
    const unsigned char c = static_cast<unsigned char>(token[0]);
    if (std::isalpha(c)) return std::toupper(c);
    if (std::isdigit(c)) return c;
    switch (token[0]) {
      case ',': return el::Key::kOemComma;
      case '.': return el::Key::kOemPeriod;
      case '/': return el::Key::kOemSlash;
      case '`': return el::Key::kOemBacktick;
      case '\\': return el::Key::kOemBackslash;
      case ';': return el::Key::kOemSemicolon;
      case '\'': return el::Key::kOemQuote;
      case '[': return el::Key::kOemLBracket;
      case ']': return el::Key::kOemRBracket;
      case '=':
      case '+': return el::Key::kPlus;
      case '-': return el::Key::kMinus;
      default: break;
    }
  }
  std::string up;
  up.reserve(token.size());
  for (char c : token) up.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
  if (up.size() >= 2 && up[0] == 'F' && std::isdigit(static_cast<unsigned char>(up[1]))) {
    const int n = std::atoi(up.c_str() + 1);
    if (n >= 1 && n <= 12) return el::Key::kF1 + (n - 1);
  }
  if (up == "ENTER" || up == "RETURN") return el::Key::kEnter;
  if (up == "ESC" || up == "ESCAPE") return el::Key::kEscape;
  if (up == "TAB") return el::Key::kTab;
  if (up == "SPACE") return el::Key::kSpace;
  if (up == "BACKSPACE" || up == "BACK") return el::Key::kBack;
  if (up == "DELETE" || up == "DEL") return el::Key::kDelete;
  if (up == "INSERT" || up == "INS") return el::Key::kInsert;
  if (up == "HOME") return el::Key::kHome;
  if (up == "END") return el::Key::kEnd;
  if (up == "PAGEUP" || up == "PGUP") return el::Key::kPageUp;
  if (up == "PAGEDOWN" || up == "PGDN") return el::Key::kPageDown;
  if (up == "LEFT") return el::Key::kLeft;
  if (up == "RIGHT") return el::Key::kRight;
  if (up == "UP") return el::Key::kUp;
  if (up == "DOWN") return el::Key::kDown;
  if (up.starts_with("VK_")) return std::atoi(up.c_str() + 3);
  return 0;
}

std::string serializeStroke(const el::KeyStroke& s) {
  if (!s.valid()) return {};
  std::string out;
  if (s.ctrl) out += "Ctrl+";
  if (s.alt) out += "Alt+";
  if (s.shift) out += "Shift+";
  out += keyNameFromVk(s.vk);
  return out;
}

el::KeyStroke parseStroke(std::string_view part) {
  el::KeyStroke st;
  size_t pos = 0;
  while (pos < part.size()) {
    size_t next = part.find('+', pos);
    // 兼容末尾本身为 "+" 的按键名
    if (next == pos && pos + 1 == part.size()) next = std::string_view::npos;
    const std::string_view tok = (next == std::string_view::npos) ? part.substr(pos) : part.substr(pos, next - pos);
    if (tok == "Ctrl" || tok == "CTRL" || tok == "ctrl") st.ctrl = true;
    else if (tok == "Alt" || tok == "ALT" || tok == "alt") st.alt = true;
    else if (tok == "Shift" || tok == "SHIFT" || tok == "shift") st.shift = true;
    else if (!tok.empty()) st.vk = vkFromKeyName(tok);
    if (next == std::string_view::npos) break;
    pos = next + 1;
  }
  return st;
}

std::wstring keyCapLabel(int vk) {
  const std::string name = keyNameFromVk(vk);
  if (name == "Left") return L"←";
  if (name == "Right") return L"→";
  if (name == "Up") return L"↑";
  if (name == "Down") return L"↓";
  return std::wstring(name.begin(), name.end());
}

void appendStrokeCaps(const el::KeyStroke& s, std::vector<std::wstring>& out) {
  if (!s.valid()) return;
  if (s.ctrl) out.push_back(L"Ctrl");
  if (s.alt) out.push_back(L"Alt");
  if (s.shift) out.push_back(L"Shift");
  out.push_back(keyCapLabel(s.vk));
}

bool noBlockingModal(const std::shared_ptr<AppController>& ctrl) {
  const auto& conn = ctrl->connectorsController();
  const bool has_connector_modal =
      ctrl->activePage() == MainPage::Plugins && conn &&
      (conn->isInstallWizardOpen() ||
       conn->isActivationModalVisible() ||
       conn->pendingAccountConfirm().has_value());
  return !ctrl->pendingApproval().has_value() &&
         !ctrl->pendingSshTofuQuestion().has_value() &&
         !ctrl->isRenameModalOpen() &&
         !ctrl->isQuitConfirmModalOpen() &&
         !ctrl->isUpdateDialogOpen() &&
         !ctrl->isSignInModalOpen() &&
         !ctrl->isSignOutModalOpen() &&
         !ctrl->isSshWorkspaceModalOpen() &&
         !ctrl->isMcpImportModalOpen() &&
         !ctrl->isChatImportModalOpen() &&
         !has_connector_modal &&
         ctrl->sidebarActionModal().kind == SidebarModalKind::None &&
         !ctrl->isTeamDisableConfirmOpen() &&
         !ctrl->pendingFeedbackModal().has_value();
}

}  // namespace

const std::vector<ShortcutCatalogEntry>& shortcutCatalog() {
  constexpr auto chord = [](int vk, bool ctrl, bool shift = false, bool alt = false) -> el::KeyChord {
    el::KeyChord c;
    c.first.vk = vk;
    c.first.ctrl = ctrl;
    c.first.shift = shift;
    c.first.alt = alt;
    return c;
  };
  static const std::vector<ShortcutCatalogEntry> kCatalog = {
      // ---- 应用操作（可编辑）----
      {"shortcuts.open", ShortcutGroup::Application, L"快捷键速查", L"Open keyboard shortcuts",
       chord(el::Key::kOemSlash, true), true},
      {"session.new", ShortcutGroup::Application, L"新建会话", L"New session",
       chord(el::Key::kN, true), true},
      {"workbench.toggleSidebar", ShortcutGroup::Application, L"切换左侧栏", L"Toggle left sidebar",
       chord(el::Key::kB, true), true},
      {"sidebar.search", ShortcutGroup::Application, L"搜索会话", L"Search sessions",
       chord(el::Key::kK, true), true},
      {"sidebar.locateSession", ShortcutGroup::Application, L"定位当前会话", L"Locate current session",
       chord(el::Key::kL, true, true), true},
      {"workspace.add", ShortcutGroup::Application, L"添加工作区", L"Add workspace",
       chord(el::Key::kO, true), true},
      {"workspace.openLocal", ShortcutGroup::Application, L"在文件夹中打开工作区", L"Open workspace folder",
       chord(el::Key::kO, true, false, true), true},
      {"session.rename", ShortcutGroup::Application, L"重命名会话", L"Rename session",
       chord(el::Key::kG, true, false, true), true},
      {"session.fork", ShortcutGroup::Application, L"分叉会话", L"Fork session",
       chord(el::Key::kF, true, false, true), true},
      {"session.sideChat", ShortcutGroup::Application, L"侧边对话", L"Side chat",
       chord(el::Key::kS, true, false, true), true},
      {"session.archive", ShortcutGroup::Application, L"归档会话", L"Archive session",
       chord(el::Key::kA, true, true), true},
      {"session.toggleRead", ShortcutGroup::Application, L"标记已读 / 未读", L"Toggle read / unread",
       chord(el::Key::kU, true, true), true},
      {"workbench.toggleSettings", ShortcutGroup::Application, L"打开设置", L"Open settings",
       chord(el::Key::kOemComma, true), true},
      {"fontSize.increase", ShortcutGroup::Application, L"增大字号", L"Increase font size",
       chord(el::Key::kPlus, true), true},
      {"fontSize.decrease", ShortcutGroup::Application, L"减小字号", L"Decrease font size",
       chord(el::Key::kMinus, true), true},
      {"workbench.toggleDock", ShortcutGroup::Application, L"切换右侧栏", L"Toggle right sidebar",
       chord(el::Key::kB, true, false, true), true},
      {"dock.openFiles", ShortcutGroup::Application, L"打开文件面板", L"Open files panel",
       chord(el::Key::kP, true), true},
      {"dock.openBrowser", ShortcutGroup::Application, L"新建浏览器标签", L"New browser tab",
       chord(el::Key::kT, true), true},
      {"dock.openTerminal", ShortcutGroup::Application, L"新建终端", L"New terminal",
       chord(el::Key::kOemBacktick, true), true},
      {"dock.splitPane", ShortcutGroup::Application, L"分屏", L"Split pane",
       chord(el::Key::kOemBackslash, true), true},
      {"dock.toggleFullscreen", ShortcutGroup::Application, L"右侧栏全屏切换", L"Toggle pane fullscreen",
       chord(el::Key::kEnter, true, false, true), true},
      {"dock.refreshActiveTab", ShortcutGroup::Application, L"刷新当前页面", L"Refresh current tab",
       chord(el::Key::kR, true), true},
      {"dock.findInFile", ShortcutGroup::Application, L"在文件中查找", L"Find in file",
       chord(el::Key::kF, true), true},
      {"dock.closeActiveTab", ShortcutGroup::Application, L"关闭当前页面", L"Close current tab",
       chord(el::Key::kW, true), true},

      // ---- 消息输入（固定只读参考项）----
      {"input.send", ShortcutGroup::Input, L"发送消息", L"Send message", {}, false, L"Enter", L"Enter"},
      {"input.newline", ShortcutGroup::Input, L"换行", L"New line", {}, false, L"Shift+Enter", L"Shift+Enter"},
      {"input.complementary", ShortcutGroup::Input, L"使用互补的排队 / 插话发送", L"Send with complementary Queue / Steer",
       {}, false, L"Ctrl+Enter", L"Ctrl+Enter"},
      {"input.slash", ShortcutGroup::Input, L"打开指令菜单", L"Open command menu", {}, false, L"/", L"/"},
      {"input.mention", ShortcutGroup::Input, L"打开引用菜单", L"Open mention menu", {}, false, L"@", L"@"},
      {"agent.stopTurn", ShortcutGroup::Input, L"停止生成", L"Stop generating",
       chord(el::Key::kEscape, false), false, L"Esc+Esc", L"Esc+Esc"},

      // ---- 菜单与弹层（固定只读参考项）----
      {"menu.move", ShortcutGroup::Menus, L"移动菜单选择", L"Move menu selection", {}, false, L"↑ / ↓", L"↑ / ↓"},
      {"menu.select", ShortcutGroup::Menus, L"选择菜单项", L"Select menu item", {}, false, L"Enter", L"Enter"},
      {"menu.dismiss", ShortcutGroup::Menus, L"关闭菜单或顶层弹窗", L"Close menu or top dialog", {}, false, L"Esc", L"Esc"},

      // ---- 审批区域（固定只读参考项，对齐原版 ui-approval）----
      {"approval.allow", ShortcutGroup::Approval, L"允许当前工具调用", L"Allow pending approval", {}, false, L"Enter", L"Enter"},
      {"approval.reject", ShortcutGroup::Approval, L"拒绝当前工具调用", L"Reject pending approval", {}, false, L"Esc", L"Esc"},
  };
  return kCatalog;
}

std::string serializeKeyChord(const el::KeyChord& chord) {
  if (!chord.valid()) return {};
  std::string out = serializeStroke(chord.first);
  if (chord.isChord()) {
    out += " ";
    out += serializeStroke(chord.second);
  }
  return out;
}

el::KeyChord parseKeyChord(std::string_view spec) {
  el::KeyChord out;
  std::istringstream iss{std::string(spec)};
  std::string first_s;
  std::string second_s;
  if (!(iss >> first_s)) return out;
  out.first = parseStroke(first_s);
  if (iss >> second_s) {
    out.second = parseStroke(second_s);
  }
  return out;
}

el::KeyChord resolveShortcutChord(const compat::NativeUiConfig& cfg, std::string_view command_id) {
  for (const auto& e : shortcutCatalog()) {
    if (command_id == e.id) {
      if (!e.editable) return e.default_chord;
      if (auto it = cfg.custom_shortcuts.find(std::string(command_id)); it != cfg.custom_shortcuts.end()) {
        return it->second.empty() ? el::KeyChord{} : parseKeyChord(it->second);
      }
      return e.default_chord;
    }
  }
  return {};
}

std::vector<std::wstring> splitShortcutKeyCaps(const el::KeyChord& chord) {
  std::vector<std::wstring> caps;
  if (!chord.valid()) return caps;
  appendStrokeCaps(chord.first, caps);
  if (chord.isChord()) {
    caps.push_back(L" → ");
    appendStrokeCaps(chord.second, caps);
  }
  return caps;
}

size_t countCustomizedShortcuts(const compat::NativeUiConfig& cfg, bool include_sidechat) {
  size_t count = 0;
  for (const auto& e : shortcutCatalog()) {
    if (!e.editable) continue;
    if (!include_sidechat && std::string_view(e.id) == "session.sideChat") continue;
    if (cfg.custom_shortcuts.find(e.id) != cfg.custom_shortcuts.end()) {
      ++count;
    }
  }
  return count;
}

std::wstring formatShortcutDisplay(const compat::NativeUiConfig& cfg, std::string_view command_id) {
  const auto caps = splitShortcutKeyCaps(resolveShortcutChord(cfg, command_id));
  std::wstring joined;
  for (size_t i = 0; i < caps.size(); ++i) {
    const bool is_sep = (caps[i] == L" → ");
    const bool prev_sep = (i > 0 && caps[i - 1] == L" → ");
    if (i > 0 && !is_sep && !prev_sep) joined.push_back(L'+');
    joined += caps[i];
  }
  return joined;
}

void applyAppShortcutBindings(const std::shared_ptr<AppController>& ctrl) {
  auto* sm = el::shortcutsOrNull();
  if (!sm || !ctrl) return;

  const auto& cfg = ctrl->config();
  std::vector<el::ShortcutBinding> bindings;
  auto add = [&](const char* id,
                 el::ShortcutPriority prio,
                 bool allow_in_modal,
                 std::function<bool()> when,
                 std::function<void()> action) {
    const el::KeyChord chord = resolveShortcutChord(cfg, id);
    if (!chord.valid()) return;
    bindings.push_back(el::ShortcutBinding{
        id, chord, prio, allow_in_modal, std::move(when), std::move(action),
    });
  };

  add("shortcuts.open", el::ShortcutPriority::CaptureGlobal, true,
      [ctrl]() { return noBlockingModal(ctrl) && !ctrl->isShortcutRecording(); },
      [ctrl]() { ctrl->setShortcutsModalOpen(!ctrl->isShortcutsModalOpen()); });

  // 与终端/编辑器原生热键冲突的组合降级为 CaptureNonText，避免劫持终端内的 Ctrl+K/B/O/W/R/+/-
  add("workbench.toggleSidebar", el::ShortcutPriority::CaptureNonText, false, {},
      [ctrl]() { ctrl->toggleSidebar(); });

  add("sidebar.search", el::ShortcutPriority::CaptureNonText, false, {},
      [ctrl]() {
        if (!ctrl->isSidebarOpen()) {
          ctrl->setSidebarOpen(true);
          ctrl->setSidebarSearchOpen(true);
        } else {
          ctrl->toggleSidebarSearch();
        }
      });

  add("sidebar.locateSession", el::ShortcutPriority::CaptureNonText, false,
      [ctrl]() { return noBlockingModal(ctrl) && ctrl->canLocateActiveSession(); },
      [ctrl]() { ctrl->locateActiveSession(); });

  add("workspace.add", el::ShortcutPriority::CaptureNonText, false, {},
      [ctrl]() { ctrl->pickAndAddWorkspaceFolder(); });

  // 打开当前本地工作区目录（远程工作区或无路径时不触发）
  add("workspace.openLocal", el::ShortcutPriority::CaptureNonText, false,
      [ctrl]() {
        return noBlockingModal(ctrl) && !ctrl->isActiveWorkspaceRemote() &&
               !ctrl->activeWorkspacePath().empty();
      },
      [ctrl]() { ctrl->revealWorkspaceInExplorer(ctrl->activeWorkspaceUtf8()); });

  add("session.rename", el::ShortcutPriority::CaptureGlobal, false,
      [ctrl]() {
        return noBlockingModal(ctrl) && ctrl->activePage() == MainPage::Chat &&
               !ctrl->activeSessionId().empty() && !ctrl->isActiveSessionBlank();
      },
      [ctrl]() { ctrl->openRenameForSession(ctrl->activeSessionId()); });

  add("session.fork", el::ShortcutPriority::CaptureGlobal, false,
      [ctrl]() {
        return noBlockingModal(ctrl) && ctrl->activePage() == MainPage::Chat &&
               !ctrl->activeSessionId().empty() && !ctrl->isActiveSessionBlank();
      },
      [ctrl]() { ctrl->forkSessionById(ctrl->activeSessionId()); });

  // 归档当前活跃会话、切换已读/未读状态
  add("session.archive", el::ShortcutPriority::CaptureNonText, false,
      [ctrl]() {
        return noBlockingModal(ctrl) && !ctrl->activeSessionId().empty() && !ctrl->isActiveSessionBlank();
      },
      [ctrl]() { ctrl->requestArchiveSession(ctrl->activeSessionId()); });

  add("session.toggleRead", el::ShortcutPriority::CaptureNonText, false,
      [ctrl]() {
        return noBlockingModal(ctrl) && ctrl->activePage() == MainPage::Chat &&
               !ctrl->activeSessionId().empty() && !ctrl->isActiveSessionBlank();
      },
      [ctrl]() { ctrl->toggleSessionUnread(ctrl->activeSessionId()); });

  add("workbench.toggleDock", el::ShortcutPriority::CaptureGlobal, false,
      [ctrl]() { return ctrl->activePage() == MainPage::Chat; },
      [ctrl]() { ctrl->toggleDock(); });

  add("dock.openFiles", el::ShortcutPriority::CaptureGlobal, false,
      [ctrl]() { return ctrl->activePage() == MainPage::Chat; },
      [ctrl]() { ctrl->openFilesInDock(); });

  add("dock.openTerminal", el::ShortcutPriority::CaptureGlobal, false,
      [ctrl]() { return ctrl->activePage() == MainPage::Chat; },
      [ctrl]() { ctrl->openTerminalInDock(); });

  add("dock.openBrowser", el::ShortcutPriority::CaptureGlobal, false,
      [ctrl]() { return ctrl->activePage() == MainPage::Chat; },
      [ctrl]() { ctrl->openBrowserInDock(); });

  // 右侧面板内快捷键限定在 Chat 页面、面板展开且处于焦点（或全屏）作用域内触发，对齐原版 ScopedShortcuts
  add("dock.splitPane", el::ShortcutPriority::CaptureGlobal, false,
      [ctrl]() {
        return ctrl->isDockVisibleOnCurrentPage() &&
               (ctrl->isDockFocused() || ctrl->isDockFullscreen());
      },
      [ctrl]() { ctrl->splitDockPane(); });

  add("dock.toggleFullscreen", el::ShortcutPriority::CaptureGlobal, false,
      [ctrl]() {
        return ctrl->isDockVisibleOnCurrentPage() &&
               (ctrl->isDockFocused() || ctrl->isDockFullscreen());
      },
      [ctrl]() { ctrl->toggleDockFullscreen(); });

  add("dock.closeActiveTab", el::ShortcutPriority::CaptureNonText, true,
      [ctrl]() {
        if (ctrl->isDockVisibleOnCurrentPage() &&
            (ctrl->isDockFocused() || ctrl->isDockFullscreen()) &&
            noBlockingModal(ctrl) && !ctrl->isSettingsOpen() && !ctrl->isShortcutsModalOpen()) {
          return true;
        }
        return !noBlockingModal(ctrl) || ctrl->isSettingsOpen() || ctrl->isShortcutsModalOpen();
      },
      [ctrl]() {
        if (ctrl->closeTopmostModal()) return;
        ctrl->closeActiveDockTab();
      });

  add("dock.refreshActiveTab", el::ShortcutPriority::CaptureNonText, false,
      [ctrl]() {
        return ctrl->isDockVisibleOnCurrentPage() &&
               (ctrl->isDockFocused() || ctrl->isDockFullscreen());
      },
      [ctrl]() { ctrl->refreshActiveDockTab(); });

  add("dock.findInFile", el::ShortcutPriority::CaptureGlobal, false,
      [ctrl]() {
        return ctrl->canFindInActiveDockFile() &&
               (ctrl->isDockFocused() || ctrl->isDockFullscreen());
      },
      [ctrl]() { ctrl->openFindInActiveDockFile(); });

  if (ctrl->isSidechatEnabled()) {
    add("session.sideChat", el::ShortcutPriority::CaptureNonText, false,
        [ctrl]() {
          return ctrl->isSidechatEnabled() && ctrl->activePage() == MainPage::Chat &&
                 !ctrl->activeSessionId().empty() && !ctrl->isActiveSessionBlank();
        },
        [ctrl]() { ctrl->forkSideSession(); });
  }

  add("fontSize.increase", el::ShortcutPriority::CaptureNonText, false, {},
      [ctrl]() { ctrl->adjustFontSize(1); });

  // 默认 Ctrl+= 时同步兼容 Ctrl+Shift+= (Ctrl++) 增大字号
  {
    const el::KeyChord inc_chord = resolveShortcutChord(cfg, "fontSize.increase");
    if (inc_chord.valid() && !inc_chord.isChord() &&
        inc_chord.first.vk == el::Key::kPlus && inc_chord.first.ctrl &&
        !inc_chord.first.shift && !inc_chord.first.alt) {
      el::KeyChord shift_plus{};
      shift_plus.first = {el::Key::kPlus, true, true, false};
      bindings.push_back(el::ShortcutBinding{
          "fontSize.increase.shift", shift_plus, el::ShortcutPriority::CaptureNonText,
          false, {}, [ctrl]() { ctrl->adjustFontSize(1); },
      });
    }
  }

  add("fontSize.decrease", el::ShortcutPriority::CaptureNonText, false, {},
      [ctrl]() { ctrl->adjustFontSize(-1); });

  add("session.new", el::ShortcutPriority::CaptureNonText, false, {},
      [ctrl]() { ctrl->createNewSession(); });

  add("workbench.toggleSettings", el::ShortcutPriority::CaptureGlobal, true,
      [ctrl]() { return noBlockingModal(ctrl) && !ctrl->isShortcutsModalOpen(); },
      [ctrl]() { ctrl->setSettingsOpen(!ctrl->isSettingsOpen()); });

  // 对齐原版限定作用域双按 Esc 停止对话：仅在聊天主区运行中、无浮层/审批/提问接管时生效
  add("agent.stopTurn", el::ShortcutPriority::BubbleFallback, false,
      [ctrl]() {
        return ctrl->activePage() == MainPage::Chat &&
               ctrl->isAgentRunning() &&
               !ctrl->pendingApproval().has_value() &&
               !ctrl->pendingUserQuestion().has_value() &&
               !el::hasActiveOverlayIntersecting({0.f, 0.f, 100000.f, 100000.f});
      },
      [ctrl]() { ctrl->handleEscStopAttempt(); });

  // 对齐原版 createComposerFileIntake：聊天主区无编辑焦点冒泡兜底接收 Ctrl+V 图片或文件（绝不劫持其他输入控件与纯文本）
  {
    el::KeyChord paste_chord{};
    paste_chord.first = {el::Key::kV, true, false, false};
    bindings.push_back(el::ShortcutBinding{
        "composer.pasteAttachment",
        paste_chord,
        el::ShortcutPriority::BubbleFallback,
        false,
        [ctrl]() {
          if (ctrl->hasAnyBlockingModalOpen()) return false;
          if (ctrl->activePage() != MainPage::Chat || ctrl->isDockFocused()) return false;
          if (ctrl->needsOnboardingSetup() || ctrl->activeWorkspacePath().empty()) return false;
          if (ctrl->pendingApproval().has_value() || ctrl->pendingUserQuestion().has_value() ||
              ctrl->pendingPlanReview().has_value()) {
            return false;
          }
          if (ctrl->activeSubagentLineage().is_subagent && !ctrl->activeSubagentLineage().continuable) return false;
          if (el::hasActiveOverlayIntersecting({0.f, 0.f, 100000.f, 100000.f})) return false;
          if (el::platform().hasClipboardFiles()) return true;
          if (!el::platform().hasClipboardImage()) return false;
          return !el::platform().hasClipboardText() || !el::platform().clipboardHasOfficeRichFormat();
        },
        [ctrl]() {
          if (ctrl->pasteClipboardPayloadIfAvailable()) ctrl->requestFocusComposer();
        },
    });
  }

  sm->setBindings(std::move(bindings));
}

}  // namespace dsh::ui
