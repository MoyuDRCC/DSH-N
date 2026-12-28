#include "plugin/desktop/cua/cua_skill.h"

#include "plugin/desktop/cua/cua_guidance.h"

namespace dsh::plugin::cua {

std::string_view builtinComputerUseSkillDescription() noexcept {
  return "MUST read and follow this entire skill before any cua tool call, including capability queries, "
         "accessibility reads, screenshots, app/window operations, and input actions. Defines rules for "
         "minimizing disruption, handling failures, obtaining user approval, and protecting privacy. "
         "If this skill cannot be read, stop before using cua.";
}

std::string_view builtinComputerUseApiOnlySkillDescription() noexcept {
  return "MUST read and follow this entire skill before any cua tool call, including capability queries, "
         "accessibility reads, screenshots, app/window operations, and input actions. "
         "Provides the CUA API reference, initialization, and platform rules. "
         "If this skill cannot be read, stop before using cua.";
}

std::string_view builtinComputerUseDisclosureSkillDescription() noexcept {
  return "MUST read and follow this entire skill before any cua tool call, including capability queries, "
         "accessibility reads, screenshots, app/window operations, and input actions. "
         "Provides the CUA API reference, initialization, platform rules, and operating guidelines for "
         "minimizing disruption, handling failures, obtaining user approval, and protecting privacy. "
         "If this skill cannot be read, stop before using cua.";
}

std::string buildCuaDisclosureSkillMarkdown(const CuaConfig& cfg, bool include_rules) {
  const std::string api = buildCuaWindowsGuidance(cfg);
  // 关闭 offerSkill 时只披露 API 参考；开启时以规范标题同时携带平台规则与操作规范
  if (!include_rules) return api;
  return "# CUA API reference and platform rules\n\n" + api + "\n\n" +
         std::string(builtinComputerUseSkillMarkdown());
}

std::string builtinCuaToolGuidance(bool allow_system_input) {
  std::string out =
      "Windows Computer Use (`computer_use`) workflow — UI Automation first, window-scoped & consent-gated:\n\n"
      "Computer Use actions have four levels of disruption:\n\n"
      "1. **Level 1 — System input.** The action uses the system mouse or keyboard and can interrupt the user's own input. ";
  out += allow_system_input
             ? "You can request system input. `scroll` also uses the system pointer without a separate system-input approval.\n"
             : "System input requests are disabled by the user in Computer Use settings. `scroll` still uses the system pointer without a separate approval.\n";
  out +=
      "2. **Level 2 — Foreground focus.** Activating the target app takes focus from the user's current window. This does not prompt for approval.\n"
      "3. **Level 3 — Background window restore.** Restoring a minimized window changes the desktop layout without taking focus. Other windows may still cover it.\n"
      "4. **Level 4 — No interruption.** The action runs in the background without restoring a window, taking focus, or using the system mouse or keyboard.\n\n"
      "Use the least disruptive action that can complete the task. Start in the background. "
      "When a control in the current accessibility tree has the default action you need, prefer `invoke` over `click` or a coordinate click. "
      "`invoke` usually does not require activating the app and never moves the system pointer. "
      "If a minimized window must be visible, use `show` to restore it in the background (level 3) and check its state. "
      "Use `activate` only when the operation needs the foreground (level 2); explain the focus change first.\n\n"
      "1. Discover & authorize an app first: call `list_apps`, then `get_app(selector)` (triggers user approval: allow this session, allow always, deny, or deny always; never bypass a refusal). "
      "If the application is not running, `get_app` implicitly launches it in the background; use the returned `app_handle` directly (e.g. `list_windows(app_handle)`). Reserve `launch_app(app_handle)` only when the task requires a new application instance.\n"
      "2. Prefer UI Automation over raw pixels: call `get_state(app_handle, window_id)` to inspect the accessibility tree (`snapshot_id` + element refs `e1`, `e2`, ...) and interact via `invoke`, `set_value` (preferred for editable fields supporting ValuePattern), `select_text`, `list_actions`, or `perform_action` (e.g. `Scroll.Scroll` / `Scroll.SetScrollPercent` for background scrolling without taking focus). "
      "If `hasUnreadableElements` is true, re-read `get_state` or inspect with `screenshot` before concluding a control is absent.\n";
  const char* bg_limits =
      "Windows background input (`PostMessage`) limits: simulated keyboard does not support UWP apps (`AttachThreadInput` unavailable); "
      "modifier/multi-key chords may be unreliable in some apps; simulated mouse does not support frameworks with `EnableMouseInPointer` "
      "(UWP, WPF, WinUI), whereas Chromium/Win32 apps usually work. Prefer UIA patterns on UWP/WinUI/WPF before falling back.\n";
  if (allow_system_input) {
    out +=
        "3. Background window-message input (Level 4, default): `mouse_move`, `click`, `toggle_mouse`, `drag`, `type_text`, `paste`, `press_key`, and `send_key_event` default to background window messages (`use_system_input: false`) without taking focus or moving the physical mouse. Target elements via `element_id` (with `snapshot_id`), `screenshot` pixel `(x, y)`, or `relative: true` (`0..999` thousandths). `mouse_move` also accepts `move_by: true` with signed 32-bit `x`/`y` relative motion from the client-area center (clamped to the client area) on the window route, or system relative motion on the system route; for moveBy, match `use_system_input` to a held mouse button or the call fails with INPUT_BUSY.";
    out += bg_limits;
    out +=
        "4. Level 1 system input fallback: pass `use_system_input: true` on `mouse_move`, `toggle_mouse`, `click`, `drag`, `press_key`, or `send_key_event` only when background messages or UIA do not reach the control (e.g. non-client titlebar/chrome, WinUI/UWP/WPF controls without UIA patterns, or apps ignoring posted messages). Level 1 requires the target window in foreground (`activate` first if needed) and user approval. `scroll` has no background-message route, uses the system pointer, and does not accept `use_system_input` or request that approval; prefer UIA scroll patterns when available. Always release any held keys/buttons (`release_held_inputs`). If `USER_RESUMED_REOBSERVE` is returned after user pause, re-run `get_state` or `screenshot` before acting.";
  } else {
    out +=
        "3. Background window-message input (Level 4): `mouse_move`, `click`, `toggle_mouse`, `drag`, `type_text`, `paste`, `press_key`, `send_key_event`, and `release_held_inputs` work in the background without moving the physical mouse or taking focus. Target elements via `element_id` (with `snapshot_id`), `screenshot` pixel `(x, y)`, or `relative: true` (`0..999` thousandths). `mouse_move` also accepts `move_by: true` with signed 32-bit `x`/`y` relative motion from the client-area center (clamped to the client area).";
    out += bg_limits;
    out +=
        "4. The `use_system_input: true` option is disabled by user settings; do not try to force system input. `scroll` remains available, uses the system pointer without a separate system-input approval, and accepts only coordinates plus delta values; prefer UIA `Scroll.Scroll` / `Scroll.SetScrollPercent` when available. If a control ignores both UIA and background window messages, ask the user rather than trying to force system input.";
  }
  return out;
}

std::string_view builtinComputerUseSkillMarkdown() noexcept {
  static constexpr char kSkill[] =
#include "cua_skill_markdown_text.inc"
      ;
  return kSkill;
}
}  // namespace dsh::plugin::cua
