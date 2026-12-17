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

#include <algorithm>
#include <string>
#include <unordered_set>
#include <vector>

namespace dsh::ui {
namespace {

constexpr int64_t kDefaultMaxElements = 2000;
constexpr int64_t kDefaultMaxDepth = 25;

// 严格校验可选 IPv4 地址（空串表示 0.0.0.0 自动绑定；禁止非法字符、端口后缀或超界段值）
bool isValidOptionalIpv4(std::string_view s) noexcept {
  if (s.empty()) return true;
  int parts = 0;
  size_t pos = 0;
  while (pos <= s.size()) {
    const size_t dot = s.find('.', pos);
    const std::string_view seg = (dot == std::string_view::npos) ? s.substr(pos) : s.substr(pos, dot - pos);
    if (seg.empty() || seg.size() > 3u) return false;
    if (seg.size() > 1u && seg[0] == '0') return false;
    int val = 0;
    for (char c : seg) {
      if (c < '0' || c > '9') return false;
      val = val * 10 + (c - '0');
    }
    if (val > 255) return false;
    ++parts;
    if (dot == std::string_view::npos) break;
    pos = dot + 1u;
  }
  return parts == 4;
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

struct CuaConfigDraft {
  std::string sig;
  bool allow_all_apps = false;
  CuaModeDraftState mode;
  std::vector<std::string> blocked_apps;
  std::wstring blocked_input;
  std::wstring max_elements_str;
  std::wstring max_depth_str;
  std::unordered_set<std::string> reset_keys;
};

void renderCuaKeywordTagEditor(const PluginFormCtx& fx,
                               std::string_view key,
                               std::wstring_view title,
                               std::wstring_view ph,
                               el::State<CuaConfigDraft> draft_st,
                               std::vector<std::string> CuaConfigDraft::*list_mem,
                               std::wstring CuaConfigDraft::*input_mem) {
  const auto snap = draft_st.get();
  const auto& items = snap.*list_mem;
  const auto& input_val = snap.*input_mem;
  const std::string key_str(key);

  auto onAdd = [draft_st, list_mem, input_mem, key_str]() mutable {
    auto d = draft_st.peek();
    const std::string kw = trimAsciiCopy(utf::wideToUtf8(d.*input_mem));
    auto& vec = d.*list_mem;
    if (!kw.empty() && std::find(vec.begin(), vec.end(), kw) == vec.end()) {
      vec.push_back(kw);
      d.reset_keys.erase(key_str);
    }
    (d.*input_mem).clear();
    draft_st.set(std::move(d));
  };

  el::ui::Key(pluginFormKeyHash("cua_kw_ed:" + key_str), [&]() {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
      fx.headRow(key, title);
      if (!items.empty()) {
        el::ui::Key(pluginFormKeyHash("cua_kw_tags:" + key_str), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).wrapItems(true).alignItems(el::Align::Center), [&]() {
            for (size_t i = 0; i < items.size(); ++i) {
              const std::wstring kw_w = utf::utf8ToWide(items[i]);
              el::ui::Key(pluginFormKeyHash(key_str + ":tag:" + items[i] + ":" + std::to_string(i)), [&]() {
                el::ui::Row(
                    el::Mod()
                        .fixedHeight(26.f)
                        .background(fx.pal.bg_subtle)
                        .border(fx.pal.border_card, 1.f)
                        .radius(999.f)
                        .padding(10.f, 0.f, 6.f, 0.f)
                        .gapSize(4.f)
                        .alignItems(el::Align::Center),
                    [&]() {
                      renderPluginFormText(kw_w, 12.f, 500, el::Tk::kColorTextPrimary, {}, true);
                      renderHoverSurface(
                          el::LayoutKind::Row,
                          el::Mod()
                              .fixedWidth(18.f)
                              .fixedHeight(18.f)
                              .alignItems(el::Align::Center)
                              .justifyContent(el::Justify::Center)
                              .cursorShape(el::CursorShape::Hand),
                          el::Color(0u), fx.pal.hover_danger, 999.f, el::Color(0u), 0.f,
                          [draft_st, list_mem, i, key_str](el::Event& ev) mutable {
                            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                              auto d = draft_st.peek();
                              auto& vec = d.*list_mem;
                              if (i < vec.size()) vec.erase(vec.begin() + static_cast<ptrdiff_t>(i));
                              d.reset_keys.erase(key_str);
                              draft_st.set(std::move(d));
                              ev.stop();
                              return true;
                            }
                            return false;
                          },
                          [&]() { renderPluginFormText(L"×", 12.5f, 600, el::Tk::kColorTextSecondary); });
                    });
              });
            }
          });
        });
      }
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
        el::ui::InputProps in;
        in.value = input_val;
        in.placeholder = ph;
        in.size = el::ControlSize::Sm;
        in.onChange = [draft_st, input_mem](std::wstring v) mutable {
          auto d = draft_st.peek();
          d.*input_mem = std::move(v);
          draft_st.set(std::move(d));
        };
        in.onSubmit = onAdd;
        el::ui::Input(in, el::Mod().growWeight(1.f));
        renderSecondaryOutlineBtn(fx.pal, fx.ctrl->tr(L"+ 添加", L"+ Add"), true, trimWideCopy(input_val).empty(),
                                  onAdd);
      });
    });
  });
}

// 渲染 Windows 桌面能力实时状态徽标栏
void renderCuaEnvStatusBadges(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const plugin::CuaEnvStatus& env,
                              bool cua_active) {
  el::ui::Key(pluginFormKeyHash("cua:env_badges"), [&]() {
    el::ui::Column(
        el::Mod()
            .fillMaxWidth()
            .background(pal.bg_subtle)
            .border(pal.border_hairline, 1.f)
            .radius(10.f)
            .padding(12.f, 10.f)
            .gapSize(8.f),
        [&]() {
          renderPluginFormText(ctrl->tr(L"Windows 桌面能力实时状态", L"Windows desktop capability status"),
                               12.5f, 600, el::Tk::kColorTextPrimary);
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).wrapItems(true).alignItems(el::Align::Center), [&]() {
            auto renderCapBadge = [&](std::wstring_view label, std::wstring_view st_txt, PluginTagTone tone) {
              el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                renderPluginFormText(label, 12.f, 400, el::Tk::kColorTextSecondary);
                renderPluginStatusTag(st_txt, tone, pal);
              });
            };
            renderCapBadge(ctrl->tr(L"交互桌面", L"Desktop"),
                           env.desktop_interactive ? ctrl->tr(L"已就绪", L"Ready") : ctrl->tr(L"已锁屏/受限", L"Locked"),
                           env.desktop_interactive ? PluginTagTone::Success : PluginTagTone::Danger);
            renderCapBadge(ctrl->tr(L"WGC 窗口捕获", L"WGC Capture"),
                           !cua_active ? ctrl->tr(L"未启用", L"Disabled")
                                       : (env.wgc_available ? ctrl->tr(L"已就绪", L"Available")
                                                            : ctrl->tr(L"PrintWindow 回退", L"Fallback")),
                           !cua_active ? PluginTagTone::Neutral
                                       : (env.wgc_available ? PluginTagTone::Success : PluginTagTone::Info));
            renderCapBadge(L"UI Automation",
                           !cua_active ? ctrl->tr(L"未启用", L"Disabled")
                                       : (env.uia_available ? ctrl->tr(L"已就绪", L"Available")
                                                            : ctrl->tr(L"不可用", L"Unavailable")),
                           !cua_active ? PluginTagTone::Neutral
                                       : (env.uia_available ? PluginTagTone::Success : PluginTagTone::Danger));
            const std::wstring desk_txt =
                std::to_wstring(env.virtual_w) + L"×" + std::to_wstring(env.virtual_h) +
                (ctrl->isEnglish() ? (L" · " + std::to_wstring(env.monitor_count) + L" disp")
                                   : (L" · " + std::to_wstring(env.monitor_count) + L" 屏"));
            renderCapBadge(ctrl->tr(L"虚拟桌面", L"Virtual Screen"), desk_txt, PluginTagTone::Neutral);
            renderCapBadge(ctrl->tr(L"进程权限", L"Privilege"),
                           env.process_elevated ? ctrl->tr(L"管理员", L"Elevated") : ctrl->tr(L"标准权限", L"Standard"),
                           env.process_elevated ? PluginTagTone::Info : PluginTagTone::Neutral);
          });
        });
  });
}

// 渲染持久化与当前会话应用授权管理区：拆分为「始终允许」与「始终拒绝」两组，各自支持一键重置为再次询问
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
          el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f), [&]() {
            renderPluginFormText(
                has_session ? ctrl->tr(L"已保存与当前会话应用授权", L"Saved & session app permissions")
                            : ctrl->tr(L"已保存的应用授权", L"Saved app permissions"),
                12.5f, 600, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));
            if (global_allow_all) {
              renderPluginStatusTag(ctrl->tr(L"全局全部放行", L"Global Allow-All"), PluginTagTone::Success, pal);
            } else if (sess_allow_all) {
              renderPluginStatusTag(ctrl->tr(L"本次会话全部放行", L"Session Allow-All"), PluginTagTone::Success, pal);
              el::ui::Key(pluginFormKeyHash("cua:revoke_allow_all"), [&]() {
                renderLinkTextBtn(pal, ctrl->tr(L"撤销全部放行", L"Revoke allow-all"), false, {},
                                  [cua_svc, sid]() { cua_svc->setSessionAllowAll(sid, false); });
              });
            }
          });
          if (allowed_rows.empty() && denied_rows.empty() && !sess_allow_all && !global_allow_all) {
            renderPluginFormText(
                has_session ? ctrl->tr(L"当前暂无已保存或本会话的应用授权记录。",
                                       L"No saved or session app permissions recorded yet.")
                            : ctrl->tr(L"当前暂无已保存的持久化应用授权记录。",
                                       L"No saved persistent app permissions recorded yet."),
                12.f, 400, el::Tk::kColorTextSecondary);
          } else {
            renderGroup("cua:grp_allow", ctrl->tr(L"始终允许", L"Always Allow"), allowed_rows, true);
            if (!allowed_rows.empty() && !denied_rows.empty()) {
              el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
            }
            renderGroup("cua:grp_deny", ctrl->tr(L"始终拒绝", L"Always Deny"), denied_rows, false);
          }
        });
  });
}

}  // namespace

void renderCuaPermissionConfigCard(const std::shared_ptr<AppController>& ctrl,
                                   const plugin::PluginRuntimeInfo& p,
                                   const DshPalette& pal) {
  // 未启用时仅展示预览与简介引导，隐藏权限开关与配置表单
  if (!p.enabled_intent) {
    renderNoticeBanner(
        pal,
        ctrl->tr(L"开启右上角开关启用「自动电脑操作」后，即可在此配置偏好设置、应用授权及桌面操作选项。",
                 L"Turn on the switch above to enable Computer use and configure preferences, app permissions, and desktop controls."));
    return;
  }

  el::ui::Key(pluginFormKeyHash("custom_card:computer-use"), [&]() {
    auto draft_st = el::ui::UseState(CuaConfigDraft{});
    // 顶部「偏好设置」各项为即时保存，不纳入下方草稿签名，避免切换偏好时覆盖未保存草稿
    auto stripImmediatePrefs = [](const nlohmann::json& j) {
      if (!j.is_object()) return j;
      nlohmann::json out = j;
      out.erase("block_preview");
      out.erase("block_animations");
      out.erase("block_system_input");
      out.erase("offer_skill");
      out.erase("approval_timeout_ms");
      return out;
    };
    const std::string cur_sig =
        stripImmediatePrefs(p.current_config).dump() + "|" + stripImmediatePrefs(p.user_config).dump();

    const bool eff_allow_all = pluginCfgBool(p, "allow_all_apps", false);
    const CuaPreferencesViewState eff_prefs{
        pluginCfgBool(p, "block_preview", false),
        pluginCfgBool(p, "block_animations", false),
        pluginCfgBool(p, "block_system_input", true),
        pluginCfgBool(p, "offer_skill", true),
        std::clamp<int64_t>(pluginCfgInt(p, "approval_timeout_ms", 30'000), 0, 600'000),
    };
    const CuaModeDraftState eff_mode{
        pluginCfgBool(p, "yield_on_user_input", true),
        pluginCfgBool(p, "preserve_clipboard", true),
        pluginCfgBool(p, "show_floating_pip", true),
        pluginCfgBool(p, "sandbox_enabled", false),
        pluginCfgStr(p, "sandbox_backend", "windows_sandbox"),
        pluginCfgStr(p, "sandbox_workspace_mount", "readonly"),
        pluginCfgStr(p, "remote_bind_host", ""),
    };
    const auto eff_blocked = readPluginJsonStringArray(p.current_config, "blocked_apps");
    const int64_t eff_max_el = isPluginFieldOverridden(p, "max_elements")
                                   ? pluginCfgInt(p, "max_elements", kDefaultMaxElements)
                                   : kDefaultMaxElements;
    const int64_t eff_max_dp = isPluginFieldOverridden(p, "max_depth")
                                   ? pluginCfgInt(p, "max_depth", kDefaultMaxDepth)
                                   : kDefaultMaxDepth;

    if (draft_st.peek().sig != cur_sig) {
      auto& d = draft_st.mutate();
      d.sig = cur_sig;
      d.allow_all_apps = eff_allow_all;
      d.mode = eff_mode;
      d.blocked_apps = eff_blocked;
      d.max_elements_str = std::to_wstring(eff_max_el);
      d.max_depth_str = std::to_wstring(eff_max_dp);
      d.reset_keys.clear();
    }

    const auto snap = draft_st.get();
    PluginFormCtx fx{ctrl, p, pal, &snap.reset_keys, [draft_st](std::string_view key) mutable {
      auto d = draft_st.peek();
      if (key == "allow_all_apps") d.allow_all_apps = false;
      else if (key == "blocked_apps") d.blocked_apps.clear();
      else if (key == "max_elements") d.max_elements_str = std::to_wstring(kDefaultMaxElements);
      else if (key == "max_depth") d.max_depth_str = std::to_wstring(kDefaultMaxDepth);
      d.reset_keys.emplace(key);
      draft_st.set(std::move(d));
    }};

    bool dirty = false;
    nlohmann::json patch = nlohmann::json::object();
    auto stageBool = [&](const char* k, bool cur_v, bool eff_v) {
      if (snap.reset_keys.contains(k) && isPluginFieldOverridden(p, k)) {
        dirty = true;
        patch[k] = nullptr;
      } else if (cur_v != eff_v) {
        dirty = true;
        patch[k] = cur_v;
      }
    };
    stageBool("allow_all_apps", snap.allow_all_apps, eff_allow_all);
    stageBool("yield_on_user_input", snap.mode.yield_on_user_input, eff_mode.yield_on_user_input);
    stageBool("preserve_clipboard", snap.mode.preserve_clipboard, eff_mode.preserve_clipboard);
    stageBool("show_floating_pip", snap.mode.show_floating_pip, eff_mode.show_floating_pip);
    stageBool("sandbox_enabled", snap.mode.sandbox_enabled, eff_mode.sandbox_enabled);
    const bool ws_mount_active =
        snap.mode.sandbox_enabled && snap.mode.sandbox_backend == "windows_sandbox";
    const bool remote_bind_active =
        snap.mode.sandbox_enabled && snap.mode.sandbox_backend == "remote_agent";
    if (snap.mode.sandbox_enabled && snap.mode.sandbox_backend != eff_mode.sandbox_backend) {
      dirty = true;
      patch["sandbox_backend"] = snap.mode.sandbox_backend;
    }
    if (ws_mount_active && snap.mode.sandbox_workspace_mount != eff_mode.sandbox_workspace_mount) {
      dirty = true;
      patch["sandbox_workspace_mount"] = snap.mode.sandbox_workspace_mount;
    }
    const std::string trimmed_bind = trimAsciiCopy(snap.mode.remote_bind_host);
    const std::string eff_bind = trimAsciiCopy(eff_mode.remote_bind_host);
    const bool bind_ok = !remote_bind_active || isValidOptionalIpv4(trimmed_bind);
    if (remote_bind_active && trimmed_bind != eff_bind) {
      dirty = true;
      if (trimmed_bind.empty() && isPluginFieldOverridden(p, "remote_bind_host")) {
        patch["remote_bind_host"] = nullptr;
      } else {
        patch["remote_bind_host"] = trimmed_bind;
      }
    }
    const bool sandbox_draft_dirty =
        (snap.mode.sandbox_enabled != eff_mode.sandbox_enabled) ||
        (snap.mode.sandbox_enabled && snap.mode.sandbox_backend != eff_mode.sandbox_backend) ||
        (ws_mount_active && snap.mode.sandbox_workspace_mount != eff_mode.sandbox_workspace_mount) ||
        (remote_bind_active && trimmed_bind != eff_bind);
    if (snap.reset_keys.contains("blocked_apps") && isPluginFieldOverridden(p, "blocked_apps")) {
      dirty = true;
      patch["blocked_apps"] = nullptr;
    } else if (snap.blocked_apps != eff_blocked) {
      dirty = true;
      patch["blocked_apps"] = snap.blocked_apps;
    }
    const bool el_ok = evaluateStagedIntField(snap.max_elements_str, 50, 2000, true, p, "max_elements", eff_max_el,
                                              snap.reset_keys, dirty, patch);
    const bool dp_ok = evaluateStagedIntField(snap.max_depth_str, 2, 30, true, p, "max_depth", eff_max_dp,
                                              snap.reset_keys, dirty, patch);

    auto cua_svc = ctrl->pluginManager().services().get<plugin::CuaAccessService>();
    const auto env = queryLiveCuaEnvStatus(cua_svc);
    const std::string sid = ctrl->activeSessionId();

    el::ui::Column(el::Mod().fillMaxWidth().gapSize(24.f), [&]() {
      renderCuaGuidanceAndPreferencesSection(ctrl, pal, env, eff_prefs, cua_svc != nullptr);

      fx.frame(
          dirty, el_ok && dp_ok && bind_ok,
          [ctrl, patch]() mutable { ctrl->savePluginConfig("computer-use", std::move(patch)); },
          [&]() {
            renderCuaEnvStatusBadges(ctrl, pal, env, cua_svc != nullptr);

            renderNoticeBanner(
                pal,
                ctrl->tr(L"默认采用本机增强模式（后台 UIA 优先 + 物理键鼠自动礼让 + 置顶悬浮窗）；也可在下方手动开启隔离沙盒实现 100% 零抢占。",
                         L"Defaults to enhanced local mode (UIA-first, physical input yield & floating PiP). Enable isolated sandbox below for 100% zero host contention."),
                true);

            renderCuaModeAndSandboxSection(
                ctrl, pal, cua_svc, snap.mode, sandbox_draft_dirty, bind_ok,
                [draft_st](std::string_view key, bool v) mutable {
                  auto d = draft_st.peek();
                  if (key == "yield_on_user_input") d.mode.yield_on_user_input = v;
                  else if (key == "preserve_clipboard") d.mode.preserve_clipboard = v;
                  else if (key == "show_floating_pip") d.mode.show_floating_pip = v;
                  else if (key == "sandbox_enabled") d.mode.sandbox_enabled = v;
                  d.reset_keys.erase(std::string(key));
                  draft_st.set(std::move(d));
                },
                [draft_st](std::string_view key, std::string v) mutable {
                  auto d = draft_st.peek();
                  if (key == "sandbox_backend") d.mode.sandbox_backend = std::move(v);
                  else if (key == "sandbox_workspace_mount") d.mode.sandbox_workspace_mount = std::move(v);
                  else if (key == "remote_bind_host") d.mode.remote_bind_host = std::move(v);
                  draft_st.set(std::move(d));
                });

            fx.divider();

            fx.toggle("allow_all_apps",
                      ctrl->tr(L"允许所有应用（不再逐个询问）", L"Allow all apps (skip per-app prompts)"),
                      ctrl->tr(L"开启后智能体可直接操控除黑名单外的全部桌面应用；关闭时默认每次访问新应用弹窗确认（可在弹窗中临时选择本次会话全部放行）。",
                               L"Grant access to all non-blocked desktop apps without prompting. When off, each new app asks once per session."),
                      snap.allow_all_apps,
                      bindStagedField(draft_st, &CuaConfigDraft::allow_all_apps, "allow_all_apps"));

            renderCuaPermissionsList(ctrl, pal, cua_svc, sid, eff_allow_all);

            fx.divider();

            renderCuaKeywordTagEditor(
                fx, "blocked_apps", ctrl->tr(L"禁止操控的应用/窗口黑名单", L"Blocked apps & window keywords"),
                ctrl->tr(L"例如 1password.exe、Keepass、WeChat、Bank（始终拦截）",
                         L"e.g. 1password.exe, Keepass, WeChat, Bank (always blocked)"),
                draft_st, &CuaConfigDraft::blocked_apps, &CuaConfigDraft::blocked_input);

            el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Start), [&]() {
              el::ui::Column(el::Mod().growWeight(1.f), [&]() {
                fx.input("max_elements", ctrl->tr(L"单次 UI 树最大元素数", L"Max UI elements"), snap.max_elements_str,
                         L"2000", !el_ok,
                         el_ok ? ctrl->tr(L"范围 50–2000，默认 2000", L"Range 50–2000, default 2000")
                               : ctrl->tr(L"请输入 50 到 2000 之间的整数", L"Enter an integer between 50 and 2000"),
                         bindStagedField(draft_st, &CuaConfigDraft::max_elements_str, "max_elements"));
              });
              el::ui::Column(el::Mod().growWeight(1.f), [&]() {
                fx.input("max_depth", ctrl->tr(L"UI 树最大遍历深度", L"Max UI tree depth"), snap.max_depth_str, L"25",
                         !dp_ok,
                         dp_ok ? ctrl->tr(L"范围 2–30，默认 25", L"Range 2–30, default 25")
                               : ctrl->tr(L"请输入 2 到 30 之间的整数", L"Enter an integer between 2 and 30"),
                         bindStagedField(draft_st, &CuaConfigDraft::max_depth_str, "max_depth"));
              });
            });
          });
    });
  });
}

}  // namespace dsh::ui
