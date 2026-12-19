#include "plugin/desktop/cua/cua_guidance.h"

#include <string_view>

namespace dsh::plugin::cua {

namespace {
#include "plugin/desktop/cua/cua_windows_guidance_text.inc"
}  // namespace

std::string buildCuaWindowsGuidance(const CuaConfig& cfg) {
  std::string out = cfg.block_system_input ? kCuaWindowsGuidanceNoSystem : kCuaWindowsGuidanceSystem;
  auto requirement = [](std::string_view action, const CuaInputGapPolicyConfig& gap) {
    return "- " + std::string(action) + " requires " + std::to_string(gap.quiet_for_ms) + " ms without " +
           (gap.keyboard_only ? "keyboard" : "desktop") + " input and waits up to " + std::to_string(gap.max_wait_ms) + " ms.";
  };
  std::string waiting;
  if (!cfg.yield_on_user_input) {
    waiting = "Input-gap waits are disabled in Computer Use settings. After approval, actions are dispatched without waiting for a quiet desktop interval.\n\n";
  } else {
    waiting =
        "Before dispatch, Windows checks for a quiet interval. If input is recent, it checks again at the interval shown below and once at the deadline.\n\n";
    waiting += cfg.input_gap.show.enabled ? requirement("`show()`", cfg.input_gap.show)
                                         : std::string("- `show()` does not wait for an input gap.");
    waiting += "\n" + requirement("`activate()`", cfg.input_gap.activate) + "\n" +
               requirement("A Windows `typeText()`, `paste()` or `scroll()` call", cfg.input_gap.use_system_input);
    if (!cfg.block_system_input) {
      waiting += "\n" + requirement("An action using `useSystemInput: true`", cfg.input_gap.use_system_input) +
                 " Explicit releases skip this check.";
    }
    waiting += "\n\n";
  }
  static constexpr std::string_view kWaitStart =
      "Before dispatch, Windows checks for a quiet interval. If input is recent, it checks again at the interval shown below and once at the deadline.";
  static constexpr std::string_view kLaunch =
      "Application launch uses the activate() policy because Windows may bring the application to the foreground.";
  if (const auto start = out.find(kWaitStart); start != std::string::npos) {
    if (const auto end = out.find(kLaunch, start); end != std::string::npos) out.replace(start, end - start, waiting);
  }
  if (cfg.recent_activity_window_ms <= 0) {
    static constexpr std::string_view kActivity =
        "\n\nAfter you read or act on a window, a notice identifies the first subsequent interaction by another agent "
        "or external input during its watch interval. Check the window before using an earlier observation.";
    if (const auto pos = out.find(kActivity); pos != std::string::npos) out.erase(pos);
  }
  out += "\n\nAccessibility tree defaults: maxElements=" + std::to_string(cfg.max_elements) + ", maxDepth=" +
         std::to_string(cfg.max_depth) + ".\n\nMaximum click holdMs: " + std::to_string(cfg.max_click_hold_ms) + " ms.";
  return out;
}

std::string buildCuaPtcInitializationGuidance() {
  return "In persistent PTC, use the host-provided bridge initialization once and retain the returned objects; "
         "cua comes from that bridge and is not a preinstalled global.\n\n"
         "Persistent PTC initialization:\n\n"
         "```ts\n"
         "var { connectCua } = await import(\"dsh:cua-bridge\");\n"
         "var cua = connectCua(() => tools.cua);\n"
         "```";
}

}  // namespace dsh::plugin::cua
