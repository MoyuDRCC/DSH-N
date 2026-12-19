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
#include <iterator>
#include <string>
#include <unordered_set>
#include <vector>

namespace dsh::ui {
namespace {

constexpr int64_t kDefaultMaxElements = 2000;
constexpr int64_t kDefaultMaxDepth = 25;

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

struct CuaConfigDraft {
  std::string sig;
  bool allow_all_apps = false;
  CuaModeDraftState mode;
  std::vector<std::string> blocked_apps;
  std::wstring blocked_input;
  std::wstring max_elements_str;
  std::wstring max_depth_str;
  std::wstring max_app_matches_str;
  std::wstring recent_activity_ms_str;
  std::wstring timeout_ms_str;
  std::wstring max_click_hold_ms_str;
  std::wstring drag_duration_ms_str;
  std::wstring drag_steps_str;
  std::wstring max_clipboard_bytes_str;
  std::string agent_preset;
  // inputGap 三方静默策略（show 可整体关闭为 'off'）
  bool input_gap_show_enabled = false;
  std::wstring input_gap_show_quiet_str;
  std::wstring input_gap_show_max_wait_str;
  std::string input_gap_show_events;
  std::wstring input_gap_activate_quiet_str;
  std::wstring input_gap_activate_max_wait_str;
  std::string input_gap_activate_events;
  std::wstring input_gap_system_quiet_str;
  std::wstring input_gap_system_max_wait_str;
  std::string input_gap_system_events;
  // standaloneRunCode 独立 runtime 与子调用调度限额
  std::wstring standalone_runtime_timeout_str;
  std::wstring standalone_runtime_max_timeout_str;
  std::wstring standalone_runtime_max_output_str;
  std::wstring standalone_executor_per_minute_str;
  std::wstring standalone_executor_parallel_str;
  // screenshotTarget 未启用时按模型路由，启用后固定长边与编码字节上限
  bool screenshot_target_enabled = false;
  std::wstring screenshot_target_long_edge_str;
  std::wstring screenshot_target_max_bytes_str;
  std::unordered_set<std::string> reset_keys;
};

struct CuaAdvancedIntField {
  const char* key;
  const wchar_t* label_zh;
  const wchar_t* label_en;
  const wchar_t* desc_zh;
  const wchar_t* desc_en;
  int64_t default_value;
  int64_t min_value;
  int64_t max_value;
  std::wstring CuaConfigDraft::*member;
};

// 嵌套配置对象的生效值：缺失字段按上游默认值回填，供回填比较与校验使用
struct CuaInputGapPolicyValue {
  bool enabled = true;
  int64_t quiet_for_ms = 500;
  int64_t max_wait_ms = 1000;
  std::string events = "keyboard";
};

struct CuaStandaloneRunCodeValue {
  int64_t timeout_ms = 120'000;
  int64_t max_timeout_ms = 600'000;
  int64_t max_output_bytes = 67'108'864;
  int64_t max_sub_calls_per_minute = 1024;
  int64_t max_parallel_sub_calls = 10;
};

struct CuaIntDraftCheck {
  bool ok = false;
  int64_t value = 0;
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
        std::clamp<int64_t>(pluginCfgInt(p, "approval_timeout_ms", 30'000), 0, kCuaApprovalTimeoutMaxMs),
    };
    const CuaModeDraftState eff_mode{
        pluginCfgBool(p, "yield_on_user_input", true),
        pluginCfgBool(p, "preserve_clipboard", true),
        pluginCfgBool(p, "show_floating_pip", true),
        pluginCfgBool(p, "requireSystemInputApproval", true),
    };
    const auto eff_blocked = readPluginJsonStringArray(p.current_config, "blocked_apps");
    const int64_t eff_max_el = isPluginFieldOverridden(p, "max_elements")
                                   ? pluginCfgInt(p, "max_elements", kDefaultMaxElements)
                                   : kDefaultMaxElements;
    const int64_t eff_max_dp = isPluginFieldOverridden(p, "max_depth")
                                   ? pluginCfgInt(p, "max_depth", kDefaultMaxDepth)
                                   : kDefaultMaxDepth;
    // 上游 CUA 的其余可调参数；此前仅在配置文件中生效，详情页需提供同一入口
    const CuaAdvancedIntField adv_fields[] = {
        {"maxAppMatches", L"应用搜索最大匹配数", L"Max app search matches",
         L"findApps 模糊搜索最多返回多少个匹配（默认 20）。", L"Maximum number of matches returned by findApps (default 20).",
         20, 1, 1000, &CuaConfigDraft::max_app_matches_str},
        {"timeoutMs", L"原生操作超时（毫秒）", L"Native operation timeout (ms)",
         L"窗口读取、UI Automation 与原生输入操作的超时（默认 60000）。",
         L"Timeout for native window reads, UI Automation and input operations (default 60000).",
         60'000, 1, 2'147'483'647, &CuaConfigDraft::timeout_ms_str},
        {"maxClickHoldMs", L"单次点击最大按住时长（毫秒）", L"Max click hold (ms)",
         L"click 的 holdMs 上限（默认 5000）。", L"Maximum click holdMs (default 5000).",
         5000, 0, 2'147'483'647, &CuaConfigDraft::max_click_hold_ms_str},
        {"dragDurationMs", L"拖拽默认持续时间（毫秒）", L"Default drag duration (ms)",
         L"未指定 durationMs 时的拖拽持续时间（默认 400）。", L"Default drag duration when durationMs is omitted (default 400).",
         400, 1, 5000, &CuaConfigDraft::drag_duration_ms_str},
        {"dragSteps", L"拖拽默认步数", L"Default drag steps",
         L"未指定 steps 时的拖拽步数（默认 20）。", L"Default drag steps when omitted (default 20).",
         20, 1, 240, &CuaConfigDraft::drag_steps_str},
        {"maxClipboardBytes", L"剪贴板快照最大字节数", L"Clipboard snapshot byte limit",
         L"粘贴载荷与粘贴前保存宿主机剪贴板的字节上限（默认 33554432，即 32 MiB）。",
         L"Maximum bytes for the paste payload and for snapshotting the host clipboard before paste (default 33554432, 32 MiB).",
         33'554'432, 1024, 2'147'483'647, &CuaConfigDraft::max_clipboard_bytes_str},
    };
    auto effAdvanced = [&](const CuaAdvancedIntField& f) {
      return isPluginFieldOverridden(p, f.key) ? pluginCfgInt(p, f.key, f.default_value) : f.default_value;
    };
    std::wstring eff_recent_activity = L"30000";
    if (p.current_config.is_object()) {
      if (const auto it = p.current_config.find("recentActivityWindowMs"); it != p.current_config.end()) {
        if (it->is_string() && it->get<std::string>() == "off") eff_recent_activity = L"off";
        else if (it->is_number_integer()) eff_recent_activity = std::to_wstring(it->get<int64_t>());
      }
    }
    std::string eff_agent_preset = "ptc";
    if (p.current_config.is_object()) {
      if (const auto it = p.current_config.find("agentPreset"); it != p.current_config.end()) {
        if (it->is_boolean() && !it->get<bool>()) eff_agent_preset = "false";
        else if (it->is_string() && !it->get_ref<const std::string&>().empty()) eff_agent_preset = it->get<std::string>();
      }
    }

    // inputGap：show 可为 'off'，其余策略固定为对象；缺失字段按上游默认值回填
    nlohmann::json cur_input_gap = nlohmann::json::object();
    if (p.current_config.is_object()) {
      if (const auto it = p.current_config.find("inputGap"); it != p.current_config.end() && it->is_object()) {
        cur_input_gap = *it;
      }
    }
    auto readGapPolicy = [&cur_input_gap](const char* key, CuaInputGapPolicyValue def, bool allow_off) {
      const auto it = cur_input_gap.find(key);
      if (it == cur_input_gap.end()) return def;
      if (allow_off && it->is_string() && it->get<std::string>() == "off") {
        def.enabled = false;
        return def;
      }
      if (!it->is_object()) return def;
      def.enabled = true;
      if (auto v = it->find("quietForMs"); v != it->end() && v->is_number_integer()) {
        def.quiet_for_ms = v->get<int64_t>();
      }
      if (auto v = it->find("maxWaitMs"); v != it->end() && v->is_number_integer()) {
        def.max_wait_ms = v->get<int64_t>();
      }
      if (auto v = it->find("events"); v != it->end() && v->is_string()) {
        const auto& ev = v->get_ref<const std::string&>();
        if (ev == "keyboard" || ev == "all") def.events = ev;
      }
      return def;
    };
    const auto eff_gap_show = readGapPolicy("show", CuaInputGapPolicyValue{false, 500, 2000, "keyboard"}, true);
    const auto eff_gap_activate = readGapPolicy("activate", CuaInputGapPolicyValue{true, 1000, 4000, "keyboard"}, false);
    const auto eff_gap_system = readGapPolicy("useSystemInput", CuaInputGapPolicyValue{true, 500, 1000, "all"}, false);

    CuaStandaloneRunCodeValue eff_sc;
    nlohmann::json cur_standalone = nlohmann::json::object();
    if (p.current_config.is_object()) {
      if (const auto it = p.current_config.find("standaloneRunCode"); it != p.current_config.end() && it->is_object()) {
        cur_standalone = *it;
        if (const auto rt = it->find("runtime"); rt != it->end() && rt->is_object()) {
          if (auto v = rt->find("timeoutMs"); v != rt->end() && v->is_number_integer()) eff_sc.timeout_ms = v->get<int64_t>();
          if (auto v = rt->find("maxTimeoutMs"); v != rt->end() && v->is_number_integer()) eff_sc.max_timeout_ms = v->get<int64_t>();
          if (auto v = rt->find("maxOutputBytes"); v != rt->end() && v->is_number_integer()) eff_sc.max_output_bytes = v->get<int64_t>();
        }
        if (const auto ex = it->find("executor"); ex != it->end() && ex->is_object()) {
          if (auto v = ex->find("maxSubCallsPerMinute"); v != ex->end() && v->is_number_integer()) eff_sc.max_sub_calls_per_minute = v->get<int64_t>();
          if (auto v = ex->find("maxParallelSubCalls"); v != ex->end() && v->is_number_integer()) eff_sc.max_parallel_sub_calls = v->get<int64_t>();
        }
      }
    }

    bool eff_screenshot_enabled = false;
    int64_t eff_screenshot_long_edge = 2048;
    int64_t eff_screenshot_max_bytes = 2'097'152;
    if (p.current_config.is_object()) {
      if (const auto it = p.current_config.find("screenshotTarget"); it != p.current_config.end() && it->is_object()) {
        eff_screenshot_enabled = true;
        if (auto v = it->find("longEdge"); v != it->end() && v->is_number_integer()) eff_screenshot_long_edge = v->get<int64_t>();
        if (auto v = it->find("maxBytes"); v != it->end() && v->is_number_integer()) eff_screenshot_max_bytes = v->get<int64_t>();
      }
    }

    if (draft_st.peek().sig != cur_sig) {
      auto& d = draft_st.mutate();
      d.sig = cur_sig;
      d.allow_all_apps = eff_allow_all;
      d.mode = eff_mode;
      d.blocked_apps = eff_blocked;
      d.max_elements_str = std::to_wstring(eff_max_el);
      d.max_depth_str = std::to_wstring(eff_max_dp);
      for (const auto& f : adv_fields) d.*f.member = std::to_wstring(effAdvanced(f));
      d.recent_activity_ms_str = eff_recent_activity;
      d.agent_preset = eff_agent_preset;
      d.input_gap_show_enabled = eff_gap_show.enabled;
      d.input_gap_show_quiet_str = std::to_wstring(eff_gap_show.quiet_for_ms);
      d.input_gap_show_max_wait_str = std::to_wstring(eff_gap_show.max_wait_ms);
      d.input_gap_show_events = eff_gap_show.events;
      d.input_gap_activate_quiet_str = std::to_wstring(eff_gap_activate.quiet_for_ms);
      d.input_gap_activate_max_wait_str = std::to_wstring(eff_gap_activate.max_wait_ms);
      d.input_gap_activate_events = eff_gap_activate.events;
      d.input_gap_system_quiet_str = std::to_wstring(eff_gap_system.quiet_for_ms);
      d.input_gap_system_max_wait_str = std::to_wstring(eff_gap_system.max_wait_ms);
      d.input_gap_system_events = eff_gap_system.events;
      d.standalone_runtime_timeout_str = std::to_wstring(eff_sc.timeout_ms);
      d.standalone_runtime_max_timeout_str = std::to_wstring(eff_sc.max_timeout_ms);
      d.standalone_runtime_max_output_str = std::to_wstring(eff_sc.max_output_bytes);
      d.standalone_executor_per_minute_str = std::to_wstring(eff_sc.max_sub_calls_per_minute);
      d.standalone_executor_parallel_str = std::to_wstring(eff_sc.max_parallel_sub_calls);
      d.screenshot_target_enabled = eff_screenshot_enabled;
      d.screenshot_target_long_edge_str = std::to_wstring(eff_screenshot_long_edge);
      d.screenshot_target_max_bytes_str = std::to_wstring(eff_screenshot_max_bytes);
      d.reset_keys.clear();
    }

    const auto snap = draft_st.get();
    PluginFormCtx fx{ctrl, p, pal, &snap.reset_keys, [draft_st, adv_fields](std::string_view key) mutable {
      auto d = draft_st.peek();
      if (key == "allow_all_apps") d.allow_all_apps = false;
      else if (key == "blocked_apps") d.blocked_apps.clear();
      else if (key == "max_elements") d.max_elements_str = std::to_wstring(kDefaultMaxElements);
      else if (key == "max_depth") d.max_depth_str = std::to_wstring(kDefaultMaxDepth);
      else if (key == "recentActivityWindowMs") d.recent_activity_ms_str = L"30000";
      else if (key == "agentPreset") d.agent_preset = "ptc";
      else if (key == "inputGap") {
        d.input_gap_show_enabled = false;
        d.input_gap_show_quiet_str = L"500";
        d.input_gap_show_max_wait_str = L"2000";
        d.input_gap_show_events = "keyboard";
        d.input_gap_activate_quiet_str = L"1000";
        d.input_gap_activate_max_wait_str = L"4000";
        d.input_gap_activate_events = "keyboard";
        d.input_gap_system_quiet_str = L"500";
        d.input_gap_system_max_wait_str = L"1000";
        d.input_gap_system_events = "all";
      } else if (key == "standaloneRunCode") {
        d.standalone_runtime_timeout_str = L"120000";
        d.standalone_runtime_max_timeout_str = L"600000";
        d.standalone_runtime_max_output_str = L"67108864";
        d.standalone_executor_per_minute_str = L"1024";
        d.standalone_executor_parallel_str = L"10";
      } else if (key == "screenshotTarget") {
        d.screenshot_target_enabled = false;
        d.screenshot_target_long_edge_str = L"2048";
        d.screenshot_target_max_bytes_str = L"2097152";
      }
      else {
        for (const auto& f : adv_fields) {
          if (key == f.key) { d.*f.member = std::to_wstring(f.default_value); break; }
        }
      }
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
    stageBool("requireSystemInputApproval", snap.mode.require_system_input_approval,
              eff_mode.require_system_input_approval);
    if (snap.reset_keys.contains("blocked_apps") && isPluginFieldOverridden(p, "blocked_apps")) {
      dirty = true;
      patch["blocked_apps"] = nullptr;
    } else if (snap.blocked_apps != eff_blocked) {
      dirty = true;
      patch["blocked_apps"] = snap.blocked_apps;
    }
    const bool el_ok = evaluateStagedIntField(snap.max_elements_str, 1, 10000, true, p, "max_elements", eff_max_el,
                                              snap.reset_keys, dirty, patch);
    const bool dp_ok = evaluateStagedIntField(snap.max_depth_str, 1, 100, true, p, "max_depth", eff_max_dp,
                                              snap.reset_keys, dirty, patch);
    std::vector<bool> adv_valid(std::size(adv_fields), true);
    for (size_t i = 0; i < std::size(adv_fields); ++i) {
      const auto& f = adv_fields[i];
      const int64_t eff = effAdvanced(f);
      adv_valid[i] = evaluateStagedIntField(snap.*f.member, f.min_value, f.max_value, true, p, f.key, eff,
                                            snap.reset_keys, dirty, patch);
    }
    bool recent_activity_ok = true;
    {
      const std::wstring raw = trimWideCopy(snap.recent_activity_ms_str);
      const bool reset = snap.reset_keys.contains("recentActivityWindowMs");
      if (reset && isPluginFieldOverridden(p, "recentActivityWindowMs")) {
        dirty = true;
        patch["recentActivityWindowMs"] = nullptr;
      } else if (raw == L"off") {
        if (eff_recent_activity != L"off") {
          dirty = true;
          patch["recentActivityWindowMs"] = "off";
        }
      } else {
        int64_t n = 0;
        if (parseStrictInt64(raw, n) && n >= 1 && n <= 2'147'483'647) {
          int64_t eff_n = 30'000;
          const bool eff_is_off = eff_recent_activity == L"off";
          if (!eff_is_off) parseStrictInt64(eff_recent_activity, eff_n);
          if (eff_is_off || n != eff_n) {
            dirty = true;
            patch["recentActivityWindowMs"] = n;
          }
        } else {
          recent_activity_ok = false;
        }
      }
    }
    if (snap.reset_keys.contains("agentPreset") && isPluginFieldOverridden(p, "agentPreset")) {
      dirty = true;
      patch["agentPreset"] = nullptr;
    } else if (snap.agent_preset != eff_agent_preset) {
      dirty = true;
      patch["agentPreset"] = (snap.agent_preset == "false") ? nlohmann::json(false) : nlohmann::json(snap.agent_preset);
    }

    // inputGap / standaloneRunCode / screenshotTarget 的嵌套整数校验与完整对象 patch
    auto checkCuaInt = [](const std::wstring& raw, int64_t def_v, int64_t min_v, int64_t max_v) -> CuaIntDraftCheck {
      const std::wstring trimmed = trimWideCopy(raw);
      if (trimmed.empty()) return {true, def_v};
      int64_t v = 0;
      if (!parseStrictInt64(trimmed, v) || v < min_v || v > max_v) return {false, 0};
      return {true, v};
    };
    const auto gap_show_quiet = checkCuaInt(snap.input_gap_show_quiet_str, 500, 1, 2'147'483'647);
    const auto gap_show_wait = checkCuaInt(snap.input_gap_show_max_wait_str, 2000, 1, 2'147'483'647);
    const auto gap_act_quiet = checkCuaInt(snap.input_gap_activate_quiet_str, 1000, 1, 2'147'483'647);
    const auto gap_act_wait = checkCuaInt(snap.input_gap_activate_max_wait_str, 4000, 1, 2'147'483'647);
    const auto gap_sys_quiet = checkCuaInt(snap.input_gap_system_quiet_str, 500, 1, 2'147'483'647);
    const auto gap_sys_wait = checkCuaInt(snap.input_gap_system_max_wait_str, 1000, 1, 2'147'483'647);
    const bool input_gap_ok = (!snap.input_gap_show_enabled || (gap_show_quiet.ok && gap_show_wait.ok)) &&
                              gap_act_quiet.ok && gap_act_wait.ok && gap_sys_quiet.ok && gap_sys_wait.ok;
    auto gapPolicyEqual = [](const CuaInputGapPolicyValue& a, const CuaInputGapPolicyValue& b) {
      if (a.enabled != b.enabled) return false;
      return !a.enabled || (a.quiet_for_ms == b.quiet_for_ms && a.max_wait_ms == b.max_wait_ms &&
                            a.events == b.events);
    };
    const CuaInputGapPolicyValue next_gap_show{snap.input_gap_show_enabled, gap_show_quiet.value,
                                              gap_show_wait.value, snap.input_gap_show_events};
    const CuaInputGapPolicyValue next_gap_activate{true, gap_act_quiet.value, gap_act_wait.value,
                                                  snap.input_gap_activate_events};
    const CuaInputGapPolicyValue next_gap_system{true, gap_sys_quiet.value, gap_sys_wait.value,
                                                snap.input_gap_system_events};
    const bool input_gap_changed = !gapPolicyEqual(next_gap_show, eff_gap_show) ||
                                   !gapPolicyEqual(next_gap_activate, eff_gap_activate) ||
                                   !gapPolicyEqual(next_gap_system, eff_gap_system);
    if (snap.reset_keys.contains("inputGap") && isPluginFieldOverridden(p, "inputGap")) {
      dirty = true;
      patch["inputGap"] = nullptr;
    } else if (input_gap_ok && input_gap_changed) {
      dirty = true;
      // 以现有 inputGap 为底合并，保留 UI 未暴露的 settings；未编辑的策略也从当前生效值补齐为完整对象
      nlohmann::json merged = cur_input_gap.is_object() ? cur_input_gap : nlohmann::json::object();
      auto putGapPolicy = [&merged](const char* key, const CuaInputGapPolicyValue& v, bool allow_off) {
        if (allow_off && !v.enabled) {
          merged[key] = "off";
          return;
        }
        nlohmann::json obj = (merged.contains(key) && merged[key].is_object()) ? merged[key] : nlohmann::json::object();
        obj["quietForMs"] = v.quiet_for_ms;
        obj["maxWaitMs"] = v.max_wait_ms;
        obj["events"] = v.events;
        merged[key] = std::move(obj);
      };
      putGapPolicy("show", next_gap_show, true);
      putGapPolicy("activate", next_gap_activate, false);
      putGapPolicy("useSystemInput", next_gap_system, false);
      patch["inputGap"] = std::move(merged);
    }

    const auto sc_timeout = checkCuaInt(snap.standalone_runtime_timeout_str, 120'000, 1, 2'147'483'647);
    const auto sc_max_timeout = checkCuaInt(snap.standalone_runtime_max_timeout_str, 600'000, 1, 2'147'483'647);
    const auto sc_output = checkCuaInt(snap.standalone_runtime_max_output_str, 67'108'864, 1024, 2'147'483'647);
    const auto sc_per_minute = checkCuaInt(snap.standalone_executor_per_minute_str, 1024, 1, 1'000'000);
    const auto sc_parallel = checkCuaInt(snap.standalone_executor_parallel_str, 10, 1, 1024);
    const bool sc_max_timeout_order_ok = !sc_timeout.ok || !sc_max_timeout.ok || sc_max_timeout.value >= sc_timeout.value;
    const bool sc_max_timeout_ok = sc_max_timeout.ok && sc_max_timeout_order_ok;
    const bool standalone_ok = sc_timeout.ok && sc_max_timeout_ok && sc_output.ok && sc_per_minute.ok && sc_parallel.ok;
    const CuaStandaloneRunCodeValue next_sc{sc_timeout.value, sc_max_timeout.value, sc_output.value,
                                            sc_per_minute.value, sc_parallel.value};
    const bool standalone_changed = next_sc.timeout_ms != eff_sc.timeout_ms ||
                                    next_sc.max_timeout_ms != eff_sc.max_timeout_ms ||
                                    next_sc.max_output_bytes != eff_sc.max_output_bytes ||
                                    next_sc.max_sub_calls_per_minute != eff_sc.max_sub_calls_per_minute ||
                                    next_sc.max_parallel_sub_calls != eff_sc.max_parallel_sub_calls;
    if (snap.reset_keys.contains("standaloneRunCode") && isPluginFieldOverridden(p, "standaloneRunCode")) {
      dirty = true;
      patch["standaloneRunCode"] = nullptr;
    } else if (standalone_ok && standalone_changed) {
      dirty = true;
      // 以现有 standaloneRunCode 为底合并，保留详情页未展示的 runtime/executor 字段
      nlohmann::json standalone = cur_standalone.is_object() ? cur_standalone : nlohmann::json::object();
      nlohmann::json runtime =
          (standalone.contains("runtime") && standalone["runtime"].is_object()) ? standalone["runtime"] : nlohmann::json::object();
      runtime["timeoutMs"] = next_sc.timeout_ms;
      runtime["maxTimeoutMs"] = next_sc.max_timeout_ms;
      runtime["maxOutputBytes"] = next_sc.max_output_bytes;
      nlohmann::json executor =
          (standalone.contains("executor") && standalone["executor"].is_object()) ? standalone["executor"] : nlohmann::json::object();
      executor["maxSubCallsPerMinute"] = next_sc.max_sub_calls_per_minute;
      executor["maxParallelSubCalls"] = next_sc.max_parallel_sub_calls;
      standalone["runtime"] = std::move(runtime);
      standalone["executor"] = std::move(executor);
      patch["standaloneRunCode"] = std::move(standalone);
    }

    const auto ss_long = checkCuaInt(snap.screenshot_target_long_edge_str, 2048, 1, 16'384);
    const auto ss_bytes = checkCuaInt(snap.screenshot_target_max_bytes_str, 2'097'152, 1024, 2'147'483'647);
    const bool screenshot_range_ok = ss_long.ok && ss_bytes.ok;
    const bool screenshot_ok = !snap.screenshot_target_enabled || screenshot_range_ok;
    if (snap.reset_keys.contains("screenshotTarget") && isPluginFieldOverridden(p, "screenshotTarget")) {
      dirty = true;
      patch["screenshotTarget"] = nullptr;
    } else if (snap.screenshot_target_enabled != eff_screenshot_enabled) {
      if (snap.screenshot_target_enabled) {
        if (screenshot_range_ok) {
          dirty = true;
          patch["screenshotTarget"] = {{"longEdge", ss_long.value}, {"maxBytes", ss_bytes.value}};
        }
      } else {
        // patch 顶层替换且 null 会删除 user_config 键，关闭后即回到按模型路由
        dirty = true;
        patch["screenshotTarget"] = nullptr;
      }
    } else if (snap.screenshot_target_enabled &&
               (ss_long.value != eff_screenshot_long_edge || ss_bytes.value != eff_screenshot_max_bytes)) {
      dirty = true;
      patch["screenshotTarget"] = {{"longEdge", ss_long.value}, {"maxBytes", ss_bytes.value}};
    }

    const bool nested_ok = input_gap_ok && standalone_ok && screenshot_ok;

    auto cua_svc = ctrl->pluginManager().services().get<plugin::CuaAccessService>();
    const auto env = queryLiveCuaEnvStatus(cua_svc);
    const std::string sid = ctrl->activeSessionId();

    el::ui::Column(el::Mod().fillMaxWidth().gapSize(24.f), [&]() {
      renderCuaGuidanceAndPreferencesSection(ctrl, pal, env, eff_prefs, cua_svc != nullptr);

      fx.frame(
          dirty, el_ok && dp_ok && recent_activity_ok && nested_ok &&
                     std::all_of(adv_valid.begin(), adv_valid.end(), [](bool ok) { return ok; }),
          [ctrl, patch]() mutable { ctrl->savePluginConfig("computer-use", std::move(patch)); },
          [&]() {
            renderCuaEnvStatusBadges(ctrl, pal, env, cua_svc != nullptr);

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

            renderNoticeBanner(
                pal,
                ctrl->tr(L"当前为本机增强模式（后台 UIA 优先 + 物理键鼠自动礼让 + 置顶悬浮窗）。",
                         L"Runs in enhanced local mode (UIA-first, physical input yield & floating PiP)."),
                true);

            renderCuaLocalOptionsSection(
                ctrl, pal, snap.mode,
                cua_svc != nullptr, eff_prefs.block_preview,
                [draft_st](std::string_view key, bool v) mutable {
                  auto d = draft_st.peek();
                  if (key == "yield_on_user_input") d.mode.yield_on_user_input = v;
                  else if (key == "preserve_clipboard") d.mode.preserve_clipboard = v;
                  else if (key == "show_floating_pip") d.mode.show_floating_pip = v;
                  else if (key == "requireSystemInputApproval") d.mode.require_system_input_approval = v;
                  d.reset_keys.erase(std::string(key));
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
                         el_ok ? ctrl->tr(L"范围 1–10000，默认 2000", L"Range 1–10000, default 2000")
                               : ctrl->tr(L"请输入 1 到 10000 之间的整数", L"Enter an integer between 1 and 10000"),
                         bindStagedField(draft_st, &CuaConfigDraft::max_elements_str, "max_elements"));
              });
              el::ui::Column(el::Mod().growWeight(1.f), [&]() {
                fx.input("max_depth", ctrl->tr(L"UI 树最大遍历深度", L"Max UI tree depth"), snap.max_depth_str, L"25",
                         !dp_ok,
                         dp_ok ? ctrl->tr(L"范围 1–100，默认 25", L"Range 1–100, default 25")
                               : ctrl->tr(L"请输入 1 到 100 之间的整数", L"Enter an integer between 1 and 100"),
                         bindStagedField(draft_st, &CuaConfigDraft::max_depth_str, "max_depth"));
              });
            });

            fx.divider();
            renderPluginFormText(ctrl->tr(L"高级设置", L"Advanced"), 13.f, 600, el::Tk::kColorTextPrimary,
                                 el::Mod().fillMaxWidth());
            const std::wstring preset_current = utf::utf8ToWide(snap.agent_preset);
            std::vector<el::ui::SelectOption> preset_opts = {
                {std::wstring(ctrl->tr(L"PTC（默认）", L"PTC (default)")), L"ptc"},
                {std::wstring(ctrl->tr(L"标准模式", L"Standard")), L"standard"},
                {std::wstring(ctrl->tr(L"对话模式", L"Chat")), L"chat"},
                {std::wstring(ctrl->tr(L"极简模式", L"Minimal")), L"minimal"},
                {std::wstring(ctrl->tr(L"Cordis 模式", L"Cordis")), L"cordis"},
                {std::wstring(ctrl->tr(L"全局注册（所有预设可用）", L"Register globally (all presets)")), L"false"},
            };
            if (std::none_of(preset_opts.begin(), preset_opts.end(),
                             [&](const el::ui::SelectOption& o) { return o.value == preset_current; })) {
              preset_opts.push_back({preset_current, preset_current});
            }
            fx.select("agentPreset", ctrl->tr(L"原始 cua 工具所属的 Agent 预设", L"Agent preset for raw cua"),
                      preset_opts, snap.agent_preset,
                      ctrl->tr(L"该预设下注册原始 cua；其他预设获得 cua_run_code。选择“全局注册”后所有预设均可直接使用 cua。",
                               L"Register raw cua for this preset and cua_run_code for the others. Global registration exposes cua to every preset."),
                      [draft_st](std::string v) mutable {
                        auto d = draft_st.peek();
                        d.agent_preset = std::move(v);
                        d.reset_keys.erase("agentPreset");
                        draft_st.set(std::move(d));
                      });
            fx.input("recentActivityWindowMs", ctrl->tr(L"窗口活动观察时长（毫秒）", L"Recent activity watch window (ms)"),
                     snap.recent_activity_ms_str, L"30000", !recent_activity_ok,
                     recent_activity_ok
                         ? ctrl->tr(L"范围 1–2147483647 毫秒（默认 30000），或输入 off 关闭活动提醒",
                                    L"1–2147483647 ms (default 30000), or off to disable activity notices")
                         : ctrl->tr(L"请输入有效毫秒数，或输入 off 关闭", L"Enter a valid millisecond value, or off"),
                     bindStagedField(draft_st, &CuaConfigDraft::recent_activity_ms_str, "recentActivityWindowMs"));
            for (size_t i = 0; i < std::size(adv_fields); ++i) {
              const auto& f = adv_fields[i];
              const std::wstring_view label = ctrl->tr(f.label_zh, f.label_en);
              const std::wstring_view desc = ctrl->tr(f.desc_zh, f.desc_en);
              const std::wstring invalid_hint =
                  ctrl->isEnglish()
                      ? (L"Enter an integer in [" + std::to_wstring(f.min_value) + L".." +
                         std::to_wstring(f.max_value) + L"]")
                      : (L"请输入 " + std::to_wstring(f.min_value) + L" 到 " +
                         std::to_wstring(f.max_value) + L" 之间的整数");
              fx.input(f.key, label, snap.*f.member, std::to_wstring(f.default_value), !adv_valid[i],
                       adv_valid[i] ? std::wstring_view(desc) : std::wstring_view(invalid_hint),
                       bindStagedField(draft_st, f.member, f.key));
            }

            auto rangeHint = [&](bool ok, int64_t def_v, int64_t min_v, int64_t max_v) -> std::wstring {
              const std::wstring lo = std::to_wstring(min_v);
              const std::wstring hi = std::to_wstring(max_v);
              const std::wstring dv = std::to_wstring(def_v);
              if (ctrl->isEnglish()) {
                return ok ? (L"Range " + lo + L"–" + hi + L", default " + dv)
                          : (L"Enter an integer from " + lo + L" to " + hi);
              }
              return ok ? (L"范围 " + lo + L"–" + hi + L"，默认 " + dv)
                        : (L"请输入 " + lo + L" 到 " + hi + L" 之间的整数");
            };
            const std::vector<el::ui::SelectOption> gap_event_opts = {
                {std::wstring(ctrl->tr(L"仅键盘（keyboard）", L"Keyboard only (keyboard)")), L"keyboard"},
                {std::wstring(ctrl->tr(L"全部输入（all）", L"All input (all)")), L"all"},
            };
            // inputGap 三方策略共用同一编辑器：策略名作标题，带前缀的 key 保证各字段独立稳定
            auto renderGapPolicy = [&](const char* prefix, std::wstring_view title,
                                       const std::wstring& quiet_val, const std::wstring& wait_val,
                                       const std::string& events_val, bool quiet_ok, bool wait_ok,
                                       int64_t quiet_def, int64_t wait_def,
                                       std::wstring CuaConfigDraft::*quiet_mem,
                                       std::wstring CuaConfigDraft::*wait_mem,
                                       std::string CuaConfigDraft::*events_mem) {
              auto titleWith = [&](const wchar_t* zh, const wchar_t* en) {
                std::wstring s(title);
                s += std::wstring(ctrl->tr(zh, en));
                return s;
              };
              const std::wstring quiet_label = titleWith(L" · 静默时长（毫秒）", L" · quiet for (ms)");
              const std::wstring wait_label = titleWith(L" · 最长等待（毫秒）", L" · max wait (ms)");
              const std::wstring events_label = titleWith(L" · 监听事件", L" · events");
              const std::string key_prefix(prefix);
              fx.input(key_prefix + ".quietForMs", quiet_label, quiet_val, std::to_wstring(quiet_def), !quiet_ok,
                       rangeHint(quiet_ok, quiet_def, 1, 2'147'483'647),
                       bindStagedField(draft_st, quiet_mem, "inputGap"));
              fx.input(key_prefix + ".maxWaitMs", wait_label, wait_val, std::to_wstring(wait_def), !wait_ok,
                       rangeHint(wait_ok, wait_def, 1, 2'147'483'647),
                       bindStagedField(draft_st, wait_mem, "inputGap"));
              fx.select(key_prefix + ".events", events_label, gap_event_opts, events_val,
                        ctrl->tr(L"keyboard 仅监听键盘按键，all 同时监听鼠标与键盘输入。",
                                 L"keyboard watches keys only; all watches pointer and keyboard input."),
                        bindStagedField(draft_st, events_mem, "inputGap"));
            };

            el::ui::Key(pluginFormKeyHash("cua_adv:inputGap"), [&]() {
              fx.subPanel(12.f, [&]() {
                fx.headRow("inputGap", ctrl->tr(L"输入静默等待（inputGap）", L"Input gap (inputGap)"));
                renderFieldHint(ctrl->tr(
                    L"在 show、activate 与系统输入前等待物理键鼠静默。保存时提交完整 inputGap，并保留未在界面展示的设置。",
                    L"Wait for physical input to go quiet before show, activate, and system input. Saving submits a complete inputGap while preserving settings not shown here."));
                fx.toggle("inputGap.show",
                          ctrl->tr(L"show() 前等待输入静默", L"Wait for quiet input before show()"),
                          ctrl->tr(L"关闭时保存为 show: 'off'；开启后使用下方 show() 策略。",
                                   L"When off, saves show: 'off'. When on, the show() policy below applies."),
                          snap.input_gap_show_enabled,
                          bindStagedField(draft_st, &CuaConfigDraft::input_gap_show_enabled, "inputGap"));
                if (snap.input_gap_show_enabled) {
                  renderGapPolicy("inputGap.show", ctrl->tr(L"show()", L"show()"),
                                  snap.input_gap_show_quiet_str, snap.input_gap_show_max_wait_str,
                                  snap.input_gap_show_events, gap_show_quiet.ok, gap_show_wait.ok, 500, 2000,
                                  &CuaConfigDraft::input_gap_show_quiet_str,
                                  &CuaConfigDraft::input_gap_show_max_wait_str,
                                  &CuaConfigDraft::input_gap_show_events);
                }
                renderGapPolicy("inputGap.activate", ctrl->tr(L"activate()", L"activate()"),
                                snap.input_gap_activate_quiet_str, snap.input_gap_activate_max_wait_str,
                                snap.input_gap_activate_events, gap_act_quiet.ok, gap_act_wait.ok, 1000, 4000,
                                &CuaConfigDraft::input_gap_activate_quiet_str,
                                &CuaConfigDraft::input_gap_activate_max_wait_str,
                                &CuaConfigDraft::input_gap_activate_events);
                renderGapPolicy("inputGap.useSystemInput",
                                ctrl->tr(L"useSystemInput（使用系统输入前）", L"useSystemInput (before system input)"),
                                snap.input_gap_system_quiet_str, snap.input_gap_system_max_wait_str,
                                snap.input_gap_system_events, gap_sys_quiet.ok, gap_sys_wait.ok, 500, 1000,
                                &CuaConfigDraft::input_gap_system_quiet_str,
                                &CuaConfigDraft::input_gap_system_max_wait_str,
                                &CuaConfigDraft::input_gap_system_events);
              });
            });

            el::ui::Key(pluginFormKeyHash("cua_adv:standaloneRunCode"), [&]() {
              fx.subPanel(12.f, [&]() {
                fx.headRow("standaloneRunCode", ctrl->tr(L"独立代码运行（standaloneRunCode）", L"Standalone code run (standaloneRunCode)"));
                renderFieldHint(ctrl->tr(
                    L"cua_run_code 独立运行时的默认/最大超时、输出上限与子调用限额；保存时提交完整 runtime 与 executor。",
                    L"Default and maximum timeout, output limit and sub-call limits for the standalone cua_run_code runtime. Saves the complete runtime and executor objects."));
                std::wstring max_timeout_hint = rangeHint(sc_max_timeout.ok, 600'000, 1, 2'147'483'647);
                if (sc_max_timeout.ok && !sc_max_timeout_order_ok) {
                  max_timeout_hint = std::wstring(ctrl->tr(L"必须不小于 runtime.timeoutMs（当前为 ",
                                                      L"Must be greater than or equal to runtime.timeoutMs (currently "));
                  max_timeout_hint += std::to_wstring(sc_timeout.value);
                  max_timeout_hint += std::wstring(ctrl->tr(L" 毫秒）。", L" ms)."));
                }
                fx.input("standaloneRunCode.runtime.timeoutMs",
                         ctrl->tr(L"runtime.timeoutMs · 默认执行超时（毫秒）", L"runtime.timeoutMs · default run timeout (ms)"),
                         snap.standalone_runtime_timeout_str, L"120000", !sc_timeout.ok,
                         rangeHint(sc_timeout.ok, 120'000, 1, 2'147'483'647),
                         bindStagedField(draft_st, &CuaConfigDraft::standalone_runtime_timeout_str, "standaloneRunCode"));
                fx.input("standaloneRunCode.runtime.maxTimeoutMs",
                         ctrl->tr(L"runtime.maxTimeoutMs · 最大执行超时（毫秒）", L"runtime.maxTimeoutMs · max run timeout (ms)"),
                         snap.standalone_runtime_max_timeout_str, L"600000", !sc_max_timeout_ok, max_timeout_hint,
                         bindStagedField(draft_st, &CuaConfigDraft::standalone_runtime_max_timeout_str, "standaloneRunCode"));
                fx.input("standaloneRunCode.runtime.maxOutputBytes",
                         ctrl->tr(L"runtime.maxOutputBytes · 最大输出字节数", L"runtime.maxOutputBytes · max output bytes"),
                         snap.standalone_runtime_max_output_str, L"67108864", !sc_output.ok,
                         rangeHint(sc_output.ok, 67'108'864, 1024, 2'147'483'647),
                         bindStagedField(draft_st, &CuaConfigDraft::standalone_runtime_max_output_str, "standaloneRunCode"));
                fx.input("standaloneRunCode.executor.maxSubCallsPerMinute",
                         ctrl->tr(L"executor.maxSubCallsPerMinute · 每分钟最大子调用数", L"executor.maxSubCallsPerMinute · max sub-calls per minute"),
                         snap.standalone_executor_per_minute_str, L"1024", !sc_per_minute.ok,
                         rangeHint(sc_per_minute.ok, 1024, 1, 1'000'000),
                         bindStagedField(draft_st, &CuaConfigDraft::standalone_executor_per_minute_str, "standaloneRunCode"));
                fx.input("standaloneRunCode.executor.maxParallelSubCalls",
                         ctrl->tr(L"executor.maxParallelSubCalls · 最大并行子调用数", L"executor.maxParallelSubCalls · max parallel sub-calls"),
                         snap.standalone_executor_parallel_str, L"10", !sc_parallel.ok,
                         rangeHint(sc_parallel.ok, 10, 1, 1024),
                         bindStagedField(draft_st, &CuaConfigDraft::standalone_executor_parallel_str, "standaloneRunCode"));
              });
            });

            el::ui::Key(pluginFormKeyHash("cua_adv:screenshotTarget"), [&]() {
              fx.subPanel(12.f, [&]() {
                fx.headRow("screenshotTarget", ctrl->tr(L"固定截图目标（screenshotTarget）", L"Fixed screenshot target (screenshotTarget)"));
                renderFieldHint(ctrl->tr(
                    L"关闭时按模型路由选择截图规格；开启后固定长边与编码字节上限。",
                    L"When off, screenshot sizing follows the model route. When on, a fixed long edge and encoded byte limit apply."));
                fx.toggle("screenshotTarget.enabled",
                          ctrl->tr(L"启用固定截图目标", L"Enable fixed screenshot target"),
                          ctrl->tr(L"关闭时保存为 null（移除用户覆盖），重新按模型路由。",
                                   L"When off, saves null (removes the user override) and returns to model routing."),
                          snap.screenshot_target_enabled,
                          bindStagedField(draft_st, &CuaConfigDraft::screenshot_target_enabled, "screenshotTarget"));
                if (snap.screenshot_target_enabled) {
                  fx.input("screenshotTarget.longEdge", ctrl->tr(L"长边上限（像素）", L"Long edge limit (px)"),
                           snap.screenshot_target_long_edge_str, L"2048", !ss_long.ok,
                           rangeHint(ss_long.ok, 2048, 1, 16'384),
                           bindStagedField(draft_st, &CuaConfigDraft::screenshot_target_long_edge_str, "screenshotTarget"));
                  fx.input("screenshotTarget.maxBytes", ctrl->tr(L"编码后字节上限", L"Encoded byte limit"),
                           snap.screenshot_target_max_bytes_str, L"2097152", !ss_bytes.ok,
                           rangeHint(ss_bytes.ok, 2'097'152, 1024, 2'147'483'647),
                           bindStagedField(draft_st, &CuaConfigDraft::screenshot_target_max_bytes_str, "screenshotTarget"));
                }
              });
            });
          });
    });
  });
}

}  // namespace dsh::ui
