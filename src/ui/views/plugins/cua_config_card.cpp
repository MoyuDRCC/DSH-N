#include "ui/views/plugins/plugin_form_primitives.h"

#include "base/utf.h"
#include "plugin/services/cua_service.h"
#include "ui/views/plugins/cua_pip_window.h"
#include "ui/widgets/form_controls.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <string>
#include <vector>

namespace dsh::ui {
namespace {

bool hasLegacySandboxConfig(const nlohmann::json& cfg) {
  if (!cfg.is_object()) return false;
  for (const char* key : {"sandbox_enabled", "sandbox_backend", "sandbox_workspace_mount", "remote_bind_host"}) {
    if (cfg.contains(key)) return true;
  }
  return false;
}

plugin::CuaEnvStatus queryLiveCuaEnvStatus(const std::shared_ptr<plugin::CuaAccessService>& svc) {
  if (svc) return svc->queryEnvStatus();
  plugin::CuaEnvStatus st;
#ifdef _WIN32
  if (HDESK hd = OpenInputDesktop(0, FALSE, DESKTOP_WRITEOBJECTS)) {
    st.desktop_interactive = true;
    CloseDesktop(hd);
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
                              const std::shared_ptr<plugin::CuaAccessService>& cua_svc,
                              const std::string& sid,
                              bool global_allow_all) {
  if (!cua_svc) return;
  const bool has_session = !sid.empty();
  const bool sess_allow_all = has_session && !global_allow_all && cua_svc->isSessionAllowAll(sid);
  const auto rows = has_session ? cua_svc->listSessionDecisions(sid) : cua_svc->listSavedAppDecisions();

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
                      .padding(10.f, 6.f)
                      .alignItems(el::Align::Center)
                      .gapSize(8.f),
                  [&]() {
                    const std::wstring title = utf::utf8ToWide(r.display_name.empty() ? r.app_id : r.display_name);
                    renderPluginFormText(title, 12.5f, 500, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f), false,
                                         true);
                    if (has_session && !r.persistent) {
                      renderPluginStatusTag(ctrl->tr(L"本会话", L"Session"), PluginTagTone::Neutral, pal);
                    }
                    const bool under_session_allow_all = has_session && (global_allow_all || sess_allow_all);
                    const std::wstring_view btn_lbl =
                        under_session_allow_all
                            ? (is_allow ? ctrl->tr(L"拒绝", L"Deny") : ctrl->tr(L"移除拒绝", L"Unblock"))
                            : (global_allow_all
                                   ? (is_allow ? ctrl->tr(L"移除", L"Remove") : ctrl->tr(L"移除拒绝", L"Unblock"))
                                   : ctrl->tr(L"再次询问", L"Ask again"));
                    renderSecondaryOutlineBtn(
                        pal, btn_lbl, true, false,
                        [cua_svc, sid, has_session, aid = r.app_id, is_allow, under_session_allow_all]() {
                          if (!has_session) {
                            cua_svc->resetSavedAppDecision(aid);
                          } else if (is_allow) {
                            // 普通模式下「再次询问」须先撤销活跃句柄与持久化授权，再清除拒绝覆盖使其真正恢复询问；
                            // 全部放行模式下「拒绝」保留会话级拒绝覆盖以压过放行规则
                            cua_svc->revokeApp(sid, aid);
                            if (!under_session_allow_all) cua_svc->clearRefusal(sid, aid);
                          } else {
                            cua_svc->clearRefusal(sid, aid);
                          }
                        });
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
          if (allowed_rows.empty() && denied_rows.empty() && !sess_allow_all && !global_allow_all) {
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
  const std::string sid = ctrl->activeSessionId();

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(24.f), [&]() {
    renderCuaGuidanceAndPreferencesSection(ctrl, pal, env, prefs, cua_svc != nullptr);

    if (hasLegacySandboxConfig(p.user_config) || hasLegacySandboxConfig(p.current_config)) {
      renderNoticeBanner(
          pal,
          ctrl->tr(L"检测到已停用的旧版 Windows Sandbox / 远程 VM 配置。Computer Use 现在只在本机 Windows 执行；请确认后清除旧配置再继续。已有“始终允许”应用授权会保留。",
                   L"Retired Windows Sandbox / remote VM settings were found. Computer Use now runs only on this local Windows desktop. Confirm and clear the legacy settings to continue. Existing always-allow app grants are kept."),
          true);
      el::ui::Key(pluginFormKeyHash("cua_clear_legacy_sandbox"), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center), [&]() {
          el::ui::ButtonProps bp;
          bp.label = ctrl->tr(L"确认并在本机运行（清除旧配置）", L"Continue locally (clear legacy settings)");
          bp.size = el::ControlSize::Sm;
          bp.type = el::ui::ButtonType::Default;
          bp.onClick = [ctrl]() {
            ctrl->savePluginConfig("computer-use",
                                    {{"sandbox_enabled", nullptr}, {"sandbox_backend", nullptr},
                                     {"sandbox_workspace_mount", nullptr}, {"remote_bind_host", nullptr}});
          };
          el::ui::Button(bp);
        });
      });
    }

    renderCuaPermissionsList(ctrl, pal, cua_svc, sid, pluginCfgBool(p, "allow_all_apps", false));
  });
}

}  // namespace dsh::ui
