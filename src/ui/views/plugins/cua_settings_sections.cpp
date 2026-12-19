#include "ui/views/plugins/cua_pip_window.h"

#include "base/utf.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/plugins/plugins_views.h"
#include "ui/widgets/view_common.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

void emitSectionText(std::wstring_view text, float sz, int weight, el::TokenId col,
                     el::Modifier mod = {}, bool mono = false, bool single = true) {
  const el::TokenId ftok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
  el::FontSpec f = el::Tok::font(ftok);
  f.size = sz;
  f.weight = weight;
  f.lineHeight = single ? 0.f : sz * 1.5f;
  el::ui::TextProps tp{text, ftok, col};
  tp.fontSpec = &f;
  if (single) { tp.maxLines = 1; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

void emitSectionSmallBtn(std::wstring_view label, el::ui::ButtonType type, bool disabled,
                         std::function<void()> on_click) {
  el::ui::ButtonProps bp;
  bp.label = label;
  bp.size = el::ControlSize::Sm;
  bp.type = type;
  bp.disabled = disabled;
  bp.onClick = std::move(on_click);
  el::ui::Button(bp);
}

// 自定义超时按毫秒精度展示为秒，避免四舍五入让标签与实际等待时长不一致
std::wstring formatCustomTimeoutLabel(int64_t ms, bool english) {
  std::wstring secs = std::to_wstring(ms / 1000);
  const int64_t frac = ms % 1000;
  if (frac > 0) {
    std::wstring digits = std::to_wstring(frac + 1000).substr(1);
    while (!digits.empty() && digits.back() == L'0') digits.pop_back();
    secs += L"." + digits;
  }
  secs += english ? L" seconds (custom)" : L" 秒（自定义）";
  return secs;
}

}  // namespace

void renderCuaGuidanceAndPreferencesSection(
    const std::shared_ptr<AppController>& ctrl,
    const DshPalette& pal,
    const plugin::CuaEnvStatus& env,
    const CuaPreferencesViewState& prefs,
    bool cua_active) {
  auto renderEnvNotice = [&](bool is_danger, std::wstring_view title, std::wstring_view body) {
    const el::Color bg = is_danger ? pal.danger.withAlpha(0.08f) : pal.warning.withAlpha(0.10f);
    const el::Color icon_col = is_danger ? pal.danger : pal.warning;
    el::ui::Row(
        el::Mod().fillMaxWidth().background(bg).radius(10.f).padding(14.f, 12.f).gapSize(8.f).alignItems(el::Align::Start),
        [&]() {
          el::ui::Box(el::Mod().padding(0.f, 2.f, 0.f, 0.f), [&]() {
            renderDshIcon(DshIcon::InfoCircle, 14.f, icon_col);
          });
          el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
            emitSectionText(title, 13.f, 500, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth(), false, false);
            emitSectionText(body, 13.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
          });
        });
  };

  // 对齐原版 PermissionPanel.tsx WindowsGuidance：桌面异常提示 + 功能说明 + 风险强调 + 桌面/权限提示 + PTC 推荐
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
    if (!env.desktop_interactive) {
      renderEnvNotice(
          true,
          ctrl->tr(L"桌面已锁定", L"Desktop is locked"),
          ctrl->tr(L"请解锁桌面，以便智能体查看并操作应用。",
                   L"Unlock the desktop so the agent can view and operate apps."));
    } else if (cua_active && !env.wgc_available) {
      renderEnvNotice(
          false,
          ctrl->tr(L"窗口截图不可用", L"Window screenshots unavailable"),
          ctrl->tr(L"当前环境不支持窗口截图。请检查或更新系统版本与显卡驱动后重试。DeepSeek Harness 仍可通过辅助功能操作应用，但识别与操作能力会受限。",
                   L"Window capture is unavailable in this environment. Check or update your OS version and graphics driver, then try again. DeepSeek Harness can still operate apps through accessibility, with reduced capability."));
    }
    el::ui::Row(
        el::Mod().fillMaxWidth().wrapItems(true).alignItems(el::Align::Center).gapSize(ctrl->isEnglish() ? 4.f : 0.f),
        [&]() {
          emitSectionText(ctrl->tr(L"自动化操作你选定的应用程序，且大多数情况下无需将应用切到前台。",
                                   L"Automate actions in apps you choose, often in the background without bringing them to the foreground."),
                          13.f, 400, el::Tk::kColorTextSecondary, el::Mod(), false, false);
          emitSectionText(ctrl->tr(L"请确保目标应用允许自动化操作，并注意操作风险。",
                                   L"Make sure the app allows automation, and use caution."),
                          13.f, 500, el::Tk::kColorTextPrimary, el::Mod(), false, false);
        });
    emitSectionText(ctrl->tr(L"使用时请保持桌面处于解锁状态。部分操作需要将目标应用切到前台。",
                             L"Keep the desktop unlocked while in use. Some actions require bringing the target app to the front."),
                    13.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
    if (!env.process_elevated) {
      emitSectionText(ctrl->tr(L"当前以普通用户权限运行，以管理员等更高权限运行的应用可能无法操作。",
                               L"Currently running with standard user privileges. Apps running with higher privileges (such as administrator) may not be controllable."),
                      13.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
    }
    emitSectionText(ctrl->tr(L"建议配合 PTC 模式使用，让智能体在同一段代码中完成应用操作并调用其他工具。可在“设置 → Agent 预设”中将其设为默认。",
                             L"We recommend using PTC mode so the agent can operate apps and call other tools in the same program. You can set it as the default in Settings → Agent presets."),
                    13.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
  });

  // 对齐原版 PreferencesSection：独立「偏好设置」卡片，各项即改即存
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
    emitSectionText(ctrl->tr(L"偏好设置", L"Preferences"), 14.f, 500, el::Tk::kColorTextPrimary);
    el::ui::Column(
        el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_hairline, 0.5f).radius(12.f).gapSize(0.f),
        [&]() {
          auto renderPrefToggle = [&](const char* block_key, std::wstring_view title, std::wstring_view desc, bool checked) {
            el::ui::Row(
                el::Mod().fillMaxWidth().minSize(0.f, 72.f).padding(16.f, 14.f).gapSize(12.f).alignItems(el::Align::Center),
                [&]() {
                  el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
                    emitSectionText(title, 13.f, 500, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth(), false, false);
                    emitSectionText(desc, 12.5f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
                  });
                  el::ui::SwitchProps sw;
                  sw.checked = checked;
                  sw.onChange = [ctrl, key = std::string(block_key)](bool positive_val) {
                    nlohmann::json patch = nlohmann::json::object();
                    patch[key] = !positive_val;
                    ctrl->savePluginConfig("computer-use", std::move(patch));
                  };
                  el::ui::Switch(sw);
                });
          };
          renderPrefToggle(
              "block_preview",
              ctrl->tr(L"显示实时预览", L"Show live previews"),
              ctrl->tr(L"智能体自动化操作应用时，在 DeepSeek Harness 中显示窗口实时预览。",
                       L"Show live previews of automated app windows inside DeepSeek Harness."),
              !prefs.block_preview);
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline), []() {});
          renderPrefToggle(
              "block_animations",
              ctrl->tr(L"显示操作动画", L"Show operation animations"),
              ctrl->tr(L"为虚拟指针显示动画效果。这会给指针操作增加一定延迟并占用额外性能开销，关闭可获得更快的执行速度。",
                       L"Animate the virtual cursor during actions. Adds a brief delay to pointer actions and uses extra resources; turn off for better performance."),
              !prefs.block_animations);
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline), []() {});
          renderPrefToggle(
              "block_system_input",
              ctrl->tr(L"允许请求使用系统鼠标和键盘", L"Allow requests to use the system mouse and keyboard"),
              ctrl->tr(L"允许智能体在会话中申请接管你的鼠标和键盘。每次会话仍需你手动确认后才会生效。",
                       L"Let the agent request control of your mouse and keyboard during a session. Your manual approval is still required once per session."),
              !prefs.block_system_input);
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline), []() {});
          el::ui::Row(
              el::Mod().fillMaxWidth().minSize(0.f, 72.f).padding(16.f, 14.f).gapSize(12.f).alignItems(el::Align::Center),
              [&]() {
                el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
                  emitSectionText(ctrl->tr(L"提供内置 computer-use 技能", L"Offer built-in computer-use skill"),
                                  13.f, 500, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth(), false, false);
                  emitSectionText(
                      ctrl->tr(L"在可用技能目录中公开 computer-use 操作规范，指导智能体优先走后台无侵入路径。",
                               L"Expose the built-in computer-use workflow skill to guide background-first desktop automation."),
                      12.5f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
                });
                el::ui::SwitchProps sw;
                sw.checked = prefs.offer_skill;
                sw.onChange = [ctrl](bool val) {
                  nlohmann::json patch = nlohmann::json::object();
                  patch["offer_skill"] = val;
                  ctrl->savePluginConfig("computer-use", std::move(patch));
                };
                el::ui::Switch(sw);
              });
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline), []() {});
          el::ui::Row(
              el::Mod().fillMaxWidth().minSize(0.f, 72.f).padding(16.f, 14.f).gapSize(12.f).alignItems(el::Align::Center),
              [&]() {
                el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
                  emitSectionText(ctrl->tr(L"审批弹窗超时时间", L"Approval prompt timeout"),
                                  13.f, 500, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth(), false, false);
                  emitSectionText(
                      ctrl->tr(L"等待用户确认应用授权或系统键鼠审批的最长时长（指针悬停或聚焦卡片时自动暂停倒计时）。",
                               L"Wait timeout for app and system-input approval prompts (countdown pauses automatically on hover/focus)."),
                      12.5f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
                });
                std::vector<el::ui::SelectOption> opts = {
                    {std::wstring(ctrl->tr(L"15 秒", L"15 seconds")), L"15000"},
                    {std::wstring(ctrl->tr(L"30 秒（默认）", L"30 seconds (default)")), L"30000"},
                    {std::wstring(ctrl->tr(L"60 秒", L"60 seconds")), L"60000"},
                    {std::wstring(ctrl->tr(L"不自动超时", L"No timeout")), L"0"},
                };
                const std::wstring cur_val = std::to_wstring(prefs.approval_timeout_ms);
                const bool matched = std::any_of(opts.begin(), opts.end(),
                                                 [&](const el::ui::SelectOption& o) { return o.value == cur_val; });
                if (!matched) {
                  opts.push_back({formatCustomTimeoutLabel(prefs.approval_timeout_ms, ctrl->isEnglish()), cur_val});
                }
                el::ui::SelectProps sel;
                sel.options = &opts;
                sel.value = cur_val;
                sel.size = el::ControlSize::Sm;
                sel.onChange = [ctrl](std::wstring v) {
                  try {
                    const int64_t ms = std::clamp<int64_t>(std::stoll(v), 0, kCuaApprovalTimeoutMaxMs);
                    nlohmann::json patch = nlohmann::json::object();
                    patch["approval_timeout_ms"] = ms;
                    ctrl->savePluginConfig("computer-use", std::move(patch));
                  } catch (...) {
                  }
                };
                el::ui::Select(sel, el::Mod().fixedWidth(164.f));
              });
        });
  });
}

void renderCuaLocalOptionsSection(
    const std::shared_ptr<AppController>& ctrl,
    const DshPalette& pal,
    const CuaModeDraftState& snap,
    bool show_open_pip,
    bool open_pip_disabled,
    std::function<void(std::string_view key, bool val)> on_toggle) {
  auto renderToggleRow = [&](std::string_view key, std::wstring_view title, std::wstring_view desc, bool checked) {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
      el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(12.f), [&]() {
        emitSectionText(title, 13.f, 500, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f), false, false);
        el::ui::SwitchProps sw;
        sw.checked = checked;
        sw.onChange = [on_toggle, k = std::string(key)](bool v) { if (on_toggle) on_toggle(k, v); };
        el::ui::Switch(sw);
      });
      emitSectionText(desc, 12.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
    });
  };
  el::ui::Column(
      el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 1.f).radius(10.f).padding(12.f, 10.f).gapSize(10.f),
      [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f), [&]() {
          emitSectionText(ctrl->tr(L"本机防抢占与悬浮监控", L"Local anti-contention & PiP monitor"),
                          12.5f, 600, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));
          if (show_open_pip) {
            el::ui::Key(0x4355415049ULL, [&]() {
              emitSectionSmallBtn(ctrl->tr(L"打开悬浮小窗", L"Open PiP"), el::ui::ButtonType::Default,
                                  open_pip_disabled, [ctrl]() { ctrl->openCuaPipWindow(); });
            });
          }
        });
        renderToggleRow("yield_on_user_input",
                        ctrl->tr(L"物理键鼠自动礼让暂停", L"Auto-yield on physical mouse/keyboard"),
                        ctrl->tr(L"执行键鼠操控时监测真实物理输入，检测到你动鼠标或按键立即暂停并交还控制权（双击 Esc 急停）。",
                                 L"Pause automation immediately if physical mouse movement or keypress is detected (double-Esc to stop)."),
                        snap.yield_on_user_input);
        renderToggleRow("preserve_clipboard",
                        ctrl->tr(L"粘贴后自动无损恢复剪贴板", L"Restore clipboard after paste"),
                        ctrl->tr(L"执行 paste 前自动快照原剪贴板文本并在粘贴落定后还原。",
                                 L"Snapshot host clipboard text before paste and restore after target consumes it."),
                        snap.preserve_clipboard);
        renderToggleRow("show_floating_pip",
                        ctrl->tr(L"运行时自动显示本机窗口投屏", L"Show live local window previews when running"),
                        ctrl->tr(L"操控应用时自动弹出不抢焦点且对截屏隐身的窗口投屏；主悬浮小窗可从上方「打开悬浮小窗」或会话活动行手动打开。",
                                 L"Show capture-excluded live previews of controlled windows. Open the main PiP manually from the button above or the active session row."),
                        snap.show_floating_pip);
        renderToggleRow("requireSystemInputApproval",
                        ctrl->tr(L"系统键鼠输入需要二次审批", L"Require approval for system input"),
                        ctrl->tr(L"关闭后，已开启系统输入时显式键鼠请求不再单独弹审批卡，但仍受总开关与前台窗口约束。",
                                 L"When off, explicit system input requests skip the separate approval prompt while still respecting the master switch and foreground window."),
                        snap.require_system_input_approval);
      });
}

}  // namespace dsh::ui
