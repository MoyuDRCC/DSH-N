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

// ---- DockWorkbenchState Agent 持久终端真实交互页签接入 ----

TerminalTabState* DockWorkbenchState::openAgentTerminalTab(
    std::string_view owner_session_id,
    std::string_view term_id,
    std::wstring title,
    std::wstring working_dir,
    std::function<void(std::string_view bytes)> on_user_input,
    bool* out_newly_opened) {
  if (out_newly_opened) *out_newly_opened = false;
  if (term_id.empty()) return nullptr;

  const std::wstring cid = utf::utf8ToWide(term_id);
  const std::string key = owner_session_id.empty() ? current_session_key_ : std::string(owner_session_id);
  auto surf = ensureSessionSurface(key);
  auto model = surf ? surf->model : nullptr;
  if (!model) return nullptr;

  if (auto* existing = findTerminal(cid)) {
    if (const auto tid = model->findContentTab(L"terminal", cid); tid.valid()) {
      model->activateTab(tid);
    }
    return existing;
  }

  auto st = std::make_unique<TerminalTabState>();
  st->content_id = cid;
  st->agent_term_id = std::string(term_id);
  st->agent_owner_session_id = key;
  st->agent_display_name = title;
  st->shell_kind = L"agent";
  st->working_dir = std::move(working_dir);
  st->started = true;
  st->exited = false;
  st->agent_user_controlled = false;
  st->agent_released = false;

  // PersistentShell 输出统一为 \n 换行，开启 convertEol 以保证真终端行首对齐
  el::terminal::TerminalOptions opt;
  opt.convertEol = true;
  st->model = std::make_shared<el::terminal::TerminalModel>(opt);

  std::weak_ptr<bool> weak_alive = alive_token_;
  st->model->setOnData([this, weak_alive, cid, on_input = std::move(on_user_input)](std::string_view bytes) {
    if (weak_alive.expired() || bytes.empty()) return;
    auto* cur = findTerminal(cid);
    if (!cur || cur->exited) return;
    // 用户在关联的 Agent 终端页签内直接键入时，自动接管控制权并把原始按键转发至底层 PTY
    if (!cur->agent_released && !cur->agent_user_controlled) {
      cur->agent_user_controlled = true;
      el::requestCompose();
    }
    if (on_input) on_input(bytes);
  });

  TerminalTabState* raw = st.get();
  terminals_[cid] = std::move(st);

  constexpr el::Color kAgentTerminalIconColor{0xFF3B82F6u};
  const std::wstring tab_title = title.empty() ? cid : title;
  el::dock::TabId replace_tid;
  if (const auto* focused = model->findPane(model->state().focusedPane)) {
    if (const auto* tab = model->findTab(focused->activeTab); tab && tab->kind == L"guide") {
      replace_tid = tab->id;
    }
  }
  el::dock::TabId tid =
      replace_tid.valid()
          ? model->replaceTab(replace_tid, L"terminal", cid, tab_title, L"terminal",
                              kAgentTerminalIconColor, true, true)
          : model->openContent(L"terminal", cid, tab_title, L"terminal", true, true, {}, true,
                               kAgentTerminalIconColor);
  model->activateTab(tid);

  if (key == current_session_key_) {
    syncClosableStates();
    persistCurrentSessionLayout();
  } else if (surf) {
    saveSessionSurfaceToDisk(key, *surf);
  }
  if (out_newly_opened) *out_newly_opened = true;
  return raw;
}

void DockWorkbenchState::appendAgentTerminalOutput(std::string_view term_id, std::string_view chunk) {
  if (term_id.empty() || chunk.empty()) return;
  auto* st = findTerminal(utf::utf8ToWide(term_id));
  if (!st || !st->model) return;
  st->model->write(chunk);
  el::requestRedraw();
}

void DockWorkbenchState::updateAgentTerminalState(std::string_view term_id,
                                                  bool user_controlled,
                                                  bool alive,
                                                  int exit_code) {
  if (term_id.empty()) return;
  auto* st = findTerminal(utf::utf8ToWide(term_id));
  if (!st) return;
  if (!st->agent_released) {
    st->agent_user_controlled = user_controlled;
  }
  if (!alive && !st->exited) {
    st->exited = true;
    st->exit_code = exit_code;
    if (st->model) {
      st->model->write("\r\n[Process exited with code " + std::to_string(exit_code) + "]\r\n");
    }
  }
  el::requestCompose();
}

void DockWorkbenchState::markAgentTerminalReleased(std::string_view term_id) {
  if (term_id.empty()) return;
  auto* st = findTerminal(utf::utf8ToWide(term_id));
  if (!st) return;
  st->agent_released = true;
  st->agent_user_controlled = true;
  el::requestCompose();
}

void DockWorkbenchState::closeAgentTerminalTab(std::string_view term_id) {
  if (term_id.empty()) return;
  const std::wstring cid = utf::utf8ToWide(term_id);
  if (const auto* st = findTerminal(cid); st && st->agent_released) return;

  for (auto& [sid_key, surf] : session_surfaces_) {
    if (!surf || !surf->model) continue;
    if (const auto tid = surf->model->findContentTab(L"terminal", cid); tid.valid()) {
      surf->model->closeTab(tid);
      if (countDockedTabs(*surf->model) == 0) {
        surf->expanded = false;
        surf->fullscreen = false;
      }
      if (sid_key == current_session_key_) {
        syncClosableStates();
        persistCurrentSessionLayout();
      } else {
        saveSessionSurfaceToDisk(sid_key, *surf);
      }
    }
  }
  if (!isContentReferencedInAnySession(L"terminal", cid)) {
    terminals_.erase(cid);
  }
  el::requestCompose();
}

std::shared_ptr<el::dock::DockModel> DockWorkbenchState::findSessionDockModel(std::string_view session_id) const {
  if (session_id.empty() || session_id == current_session_key_) return dock_model_;
  if (auto it = session_surfaces_.find(std::string(session_id)); it != session_surfaces_.end() && it->second) {
    return it->second->model;
  }
  // 未命中的非当前会话返回空指针，严禁回退至当前会话 Dock 导致跨会话终端泄漏
  return nullptr;
}

}  // namespace dsh::ui
