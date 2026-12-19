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
                              const std::string& sid) {
  if (!cua_svc) return;
  const bool has_session = !sid.empty();
  const bool sess_allow_all = has_session && cua_svc->isSessionAllowAll(sid);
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
                    const bool under_session_allow_all = has_session && sess_allow_all;
                    const std::wstring_view btn_lbl =
                        under_session_allow_all
                            ? (is_allow ? ctrl->tr(L"拒绝", L"Deny") : ctrl->tr(L"移除拒绝", L"Unblock"))
                            : ctrl->tr(L"再次询问", L"Ask again");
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
          if (allowed_rows.empty() && denied_rows.empty() && !sess_allow_all) {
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

    renderCuaPermissionsList(ctrl, pal, cua_svc, sid);
  });
}

}  // namespace dsh::ui
