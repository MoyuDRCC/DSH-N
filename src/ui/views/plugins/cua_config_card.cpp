#include "ui/views/plugins/plugin_form_primitives.h"

#include "base/utf.h"
#include "plugin/services/cua_service.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/plugins/cua_settings_sections.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <string>
#include <vector>

namespace dsh::ui {
namespace {

plugin::CuaEnvStatus queryLiveCuaEnvStatus(const std::shared_ptr<plugin::CuaAccessService>& svc) {
  if (svc) {
    // 对齐原版 PermissionPanel：状态由 CuaAccess.systemStatus → native permissionStatus 给出。
    const auto permission = svc->systemStatus();
    if (permission.ok) {
      // permissionStatus 不含 UIA 可用性；其余实时环境字段（含 uia_available）取自 CUA 宿主状态探测。
      auto st = svc->queryEnvStatus();
      st.desktop_status_known = permission.session_locked_known;
      st.desktop_interactive = permission.session_locked_known && !permission.session_locked;
      st.wgc_available = permission.capture_available;
      st.process_elevated = permission.elevated;
      return st;
    }
    return svc->queryEnvStatus();
  }
  plugin::CuaEnvStatus st;
#ifdef _WIN32
  if (HDESK hd = OpenInputDesktop(0, FALSE, DESKTOP_WRITEOBJECTS)) {
    wchar_t name[128]{};
    DWORD needed = 0;
    if (GetUserObjectInformationW(hd, UOI_NAME, name, sizeof(name), &needed)) {
      st.desktop_status_known = true;
      st.desktop_interactive = (_wcsicmp(name, L"default") == 0);
    }
    CloseDesktop(hd);
  } else if (GetLastError() == ERROR_ACCESS_DENIED) {
    st.desktop_status_known = true;
    st.desktop_interactive = false;
  }
  st.virtual_w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  st.virtual_h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  st.monitor_count = std::max(1, GetSystemMetrics(SM_CMONITORS));
  HANDLE tok = nullptr;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
    TOKEN_ELEVATION elev{};
    DWORD ret_len = 0;
    if (GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &ret_len)) {
      st.process_elevated = (elev.TokenIsElevated != 0);
    }
    CloseHandle(tok);
  }
#endif
  return st;
}

// 渲染已保存应用权限：与原版 PermissionPanel 一致按「始终允许」「始终拒绝」分组，逐项可再次询问或解除拒绝
void renderCuaPermissionsList(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const std::shared_ptr<plugin::CuaAccessService>& cua_svc) {
  if (!cua_svc) return;
  const auto rows = cua_svc->listSavedAppDecisions();

  std::vector<const plugin::CuaAppDecisionRow*> allowed_rows;
  std::vector<const plugin::CuaAppDecisionRow*> denied_rows;
  for (const auto& r : rows) {
    if (r.state == plugin::CuaAppDecisionState::Allowed) allowed_rows.push_back(&r);
    else denied_rows.push_back(&r);
  }

  auto renderGroup = [&](std::string_view grp_key,
                         std::wstring_view heading,
                         const std::vector<const plugin::CuaAppDecisionRow*>& items,
                         bool is_allow) {
    if (items.empty()) return;
    el::ui::Key(pluginFormKeyHash(grp_key), [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(6.f), [&]() {
          renderPluginStateDot(is_allow ? pal.success : pal.danger, 7.f);
          renderPluginFormText(heading, 12.f, 600, el::Tk::kColorTextSecondary);
          renderPluginStatusTag(std::to_wstring(items.size()),
                                is_allow ? PluginTagTone::Success : PluginTagTone::Danger, pal);
        });
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
          for (size_t i = 0; i < items.size(); ++i) {
            const auto& r = *items[i];
            el::ui::Key(pluginFormKeyHash(std::string(grp_key) + ":" + r.app_id) ^ static_cast<uint64_t>(i + 1), [&]() {
              el::ui::Row(
                  el::Mod()
                      .fillMaxWidth()
                      .background(pal.bg_elevated)
                      .border(pal.border_hairline, 0.5f)
                      .radius(8.f)
                      .padding(10.f, 8.f)
                      .alignItems(el::Align::Center)
                      .gapSize(8.f),
                  [&]() {
                    const std::wstring title = utf::utf8ToWide(r.display_name.empty() ? r.app_id : r.display_name);
                    auto renderAppIdentity = [&]() {
                      el::ui::Row(
                          el::Mod().fillMaxWidth().minSize(0.f, 0.f).alignItems(el::Align::Center).gapSize(10.f),
                          [&]() {
                            el::ui::Box(
                                el::Mod().fixedWidth(32.f).fixedHeight(32.f)
                                    .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                                [&]() {
                                  if (!r.icon_png_path.empty()) {
                                    const std::wstring icon_path_w = utf::utf8ToWide(r.icon_png_path);
                                    el::ui::ImageProps ip;
                                    ip.src = icon_path_w;
                                    ip.fit = el::ui::ImageFit::Contain;
                                    el::ui::Image(ip, el::Mod().fixedWidth(32.f).fixedHeight(32.f));
                                  } else {
                                    renderDshIcon(DshIcon::WarningTriangle, 22.f, pal.warning);
                                  }
                                });
                            renderPluginFormText(title, 12.5f, 500, el::Tk::kColorTextPrimary,
                                                 el::Mod().growWeight(1.f).minSize(0.f, 0.f));
                          });
                    };
                    // Tooltip 外壳是自然宽度 Stack；外层 growWeight 盒让应用身份占满剩余宽度，
                    // 保证名称完整换行且“再次询问”始终贴右，与原版 .application { flex:1 } 一致
                    el::ui::Box(el::Mod().growWeight(1.f).minSize(0.f, 0.f), [&]() {
                      if (!r.exe_path.empty()) {
                        renderDshTooltip(utf::utf8ToWide(r.exe_path), el::Placement::BelowCenter, renderAppIdentity);
                      } else {
                        renderAppIdentity();
                      }
                    });
                    renderSecondaryOutlineBtn(
                        pal, ctrl->tr(L"再次询问", L"Ask again"), true, false,
                        [cua_svc, aid = r.app_id]() { cua_svc->resetSavedAppDecision(aid); });
                  });
            });
          }
        });
      });
    });
  };

  el::ui::Key(pluginFormKeyHash("cua:session_grants"), [&]() {
    el::ui::Column(
        el::Mod()
            .fillMaxWidth()
            .background(pal.bg_subtle)
            .border(pal.border_hairline, 1.f)
            .radius(10.f)
            .padding(12.f, 10.f)
            .gapSize(10.f),
        [&]() {
          renderPluginFormText(ctrl->tr(L"已保存的应用权限", L"Saved application permissions"),
                               12.5f, 600, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));
          if (allowed_rows.empty() && denied_rows.empty()) {
            renderPluginFormText(ctrl->tr(L"当前暂无已保存的应用授权记录。",
                                          L"No saved application permissions recorded yet."),
                                 12.f, 400, el::Tk::kColorTextSecondary);
          } else {
            renderGroup("cua:grp_allow", ctrl->tr(L"始终允许", L"Always allow"), allowed_rows, true);
            if (!allowed_rows.empty() && !denied_rows.empty()) {
              el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
            }
            renderGroup("cua:grp_deny", ctrl->tr(L"始终拒绝", L"Always deny"), denied_rows, false);
          }
        });
  });
}

}  // namespace

void renderCuaPermissionConfigCard(const std::shared_ptr<AppController>& ctrl,
                                   const plugin::PluginRuntimeInfo& p,
                                   const DshPalette& pal) {
  // 对齐原版 ComputerUseSettings：禁用时详情页仅保留预览图，启用后才显示 PermissionPanel
  if (!p.enabled_intent) return;

  const CuaPreferencesViewState prefs{
      pluginCfgBool(p, "block_preview", false),
      pluginCfgBool(p, "block_animations", false),
      pluginCfgBool(p, "block_system_input", true),
  };
  auto cua_svc = ctrl->pluginManager().services().get<plugin::CuaAccessService>();
  const auto env = queryLiveCuaEnvStatus(cua_svc);

  // PermissionPanel .panels 的区块间距为 32px；预览图到首个区块由详情页外层保持 24px
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(32.f), [&]() {
    renderCuaGuidanceAndPreferencesSection(ctrl, pal, env, prefs, cua_svc != nullptr);

    renderCuaPermissionsList(ctrl, pal, cua_svc);
  });
}

}  // namespace dsh::ui
