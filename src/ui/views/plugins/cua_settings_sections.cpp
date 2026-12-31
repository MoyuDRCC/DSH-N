#include "ui/views/plugins/cua_settings_sections.h"

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/plugins/plugins_views.h"
#include "ui/widgets/view_common.h"

#include <nlohmann/json.hpp>

#include <string>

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

}  // namespace

void renderCuaGuidanceAndPreferencesSection(
    const std::shared_ptr<AppController>& ctrl,
    const DshPalette& pal,
    const plugin::CuaEnvStatus& env,
    const CuaPreferencesViewState& prefs,
    bool cua_service_present) {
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

  // WindowsGuidance：桌面异常提示 + 功能说明 + 风险强调 + 桌面/权限提示 + PTC 推荐
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
    if (!env.desktop_status_known) {
      renderEnvNotice(
          true,
          ctrl->tr(L"无法检测到可用桌面", L"Desktop session unavailable"),
          ctrl->tr(L"无法检测到可用的桌面。请在已登录的桌面环境中运行 DeepSeek Harness，然后重试。",
                   L"Could not detect an available desktop. Run DeepSeek Harness in a signed-in desktop session and try again."));
    } else if (!env.desktop_interactive) {
      renderEnvNotice(
          true,
          ctrl->tr(L"桌面已锁定", L"Desktop is locked"),
          ctrl->tr(L"请解锁桌面，以便智能体查看并操作应用。",
                   L"Unlock the desktop so the agent can view and operate apps."));
    } else if (cua_service_present && !env.wgc_available) {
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
    emitSectionText(ctrl->tr(L"智能体模式直接使用 cua，传统模式使用 cua_run_code；聊天与极简模式默认不启用。自定义预设默认使用 cua_run_code，可通过 cuaExposedTool 改为 cua 或 none。可在“设置 → Agent 预设”中切换模式。",
                             L"Agent mode exposes cua and Legacy mode exposes cua_run_code; Chat and Minimal do not enable CUA by default. Custom presets use cua_run_code by default and can override it with cuaExposedTool (cua or none). Switch modes in Settings → Agent presets."),
                    13.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
  });

  // PreferencesSection：独立「偏好设置」卡片，各项即改即存
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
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
        });
  });
}

}  // namespace dsh::ui
