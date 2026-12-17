#include "ui/views/plugins/cua_pip_window.h"

#include "base/utf.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/plugins/cua_window_helpers.h"
#include "ui/views/plugins/plugins_views.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

// 跨组件卸载/重挂共享的沙盒启停互斥锁标记，杜绝 25s 启动期间切换页面返回后并发启停
std::atomic<bool> g_sandbox_op_busy{false};

struct ResetSandboxOpBusy {
  ~ResetSandboxOpBusy() { g_sandbox_op_busy.store(false, std::memory_order_release); }
};

void emitSectionText(std::wstring_view text, float sz, int weight, el::TokenId col,
                     el::Modifier mod = {}, bool mono = false, bool single = true) {
  const el::TokenId ftok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
  el::FontSpec f = el::Tok::font(ftok);
  f.size = sz;
  f.weight = weight;
  f.lineHeight = 0.f;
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
                  const int64_t secs = std::max<int64_t>(1, (prefs.approval_timeout_ms + 500) / 1000);
                  opts.push_back({std::to_wstring(secs) + (ctrl->isEnglish() ? L" seconds (custom)" : L" 秒（自定义）"),
                                  cur_val});
                }
                el::ui::SelectProps sel;
                sel.options = &opts;
                sel.value = cur_val;
                sel.size = el::ControlSize::Sm;
                sel.onChange = [ctrl](std::wstring v) {
                  try {
                    const int64_t ms = std::clamp<int64_t>(std::stoll(v), 0, 600'000);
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

void renderCuaModeAndSandboxSection(
    const std::shared_ptr<AppController>& ctrl,
    const DshPalette& pal,
    const std::shared_ptr<plugin::CuaAccessService>& cua_svc,
    const CuaModeDraftState& snap,
    bool sandbox_draft_dirty,
    bool bind_host_valid,
    std::function<void(std::string_view key, bool val)> on_toggle,
    std::function<void(std::string_view key, std::string val)> on_select) {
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

  const auto live = cua_svc ? cua_svc->queryLiveSnapshot() : plugin::CuaLiveSnapshot{};

  // 本机防抢占与悬浮监控选项（默认模式）
  el::ui::Column(
      el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 1.f).radius(10.f).padding(12.f, 10.f).gapSize(10.f),
      [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f), [&]() {
          emitSectionText(ctrl->tr(L"本机防抢占与悬浮监控（默认模式）", L"Local anti-contention & PiP monitor (default)"),
                          12.5f, 600, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));
          if (cua_svc) {
            el::ui::Key(0x4355415049ULL, [&]() {
              emitSectionSmallBtn(ctrl->tr(L"打开悬浮小窗", L"Open PiP"), el::ui::ButtonType::Default,
                                  live.block_preview, [ctrl]() { ctrl->openCuaPipWindow(); });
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
                        ctrl->tr(L"运行时自动显示置顶悬浮小窗", L"Show floating PiP monitor when running"),
                        ctrl->tr(L"弹出不抢焦点且对截屏隐身的置顶监控窗，随时暂停、接管或急停。",
                                 L"Show capture-excluded always-on-top PiP window for pause, takeover, and stop."),
                        snap.show_floating_pip);
      });

  // 隔离沙盒桌面配置区（默认关闭，需手动开启）
  el::ui::Column(
      el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 1.f).radius(10.f).padding(12.f, 10.f).gapSize(10.f),
      [&]() {
        renderToggleRow("sandbox_enabled",
                        ctrl->tr(L"启用隔离沙盒桌面（手动开启，100% 不抢占宿主机）", L"Enable isolated sandbox desktop (opt-in, zero host contention)"),
                        ctrl->tr(L"默认关闭（走本机模式）；开启后操控在隔离 Windows 桌面中执行并实时投射到悬浮画中画小窗，点击小窗可人工接管。",
                                 L"Off by default (local mode). When enabled, executes inside an isolated Windows desktop streamed to the PiP window."),
                        snap.sandbox_enabled);

        if (snap.sandbox_enabled) {
          el::ui::Key(0x4355415342ULL, [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
          static const std::vector<el::ui::SelectOption> kBackendsZh = {
              {L"Windows Sandbox（免镜像秒开 · 零端口防防火墙）", L"windows_sandbox"},
              {L"Hyper-V VM / 远程 Windows 代理（持久化保存）", L"remote_agent"},
          };
          static const std::vector<el::ui::SelectOption> kBackendsEn = {
              {L"Windows Sandbox (fast disposable, zero-port IPC)", L"windows_sandbox"},
              {L"Hyper-V VM / Remote Windows Agent (persistent)", L"remote_agent"},
          };
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(5.f), [&]() {
            emitSectionText(ctrl->tr(L"隔离桌面后端", L"Isolated backend"), 12.5f, 500, el::Tk::kColorTextPrimary);
            el::ui::SelectProps sp;
            sp.options = ctrl->isEnglish() ? &kBackendsEn : &kBackendsZh;
            sp.value = utf::utf8ToWide(snap.sandbox_backend);
            sp.onChange = [on_select](std::wstring v) { if (on_select) on_select("sandbox_backend", utf::wideToUtf8(v)); };
            el::ui::Select(sp, el::Mod().fillMaxWidth());
          });

          if (snap.sandbox_backend == "windows_sandbox") {
            el::ui::Key(0x4355415753ULL, [&]() {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
            if (cua_svc) {
              el::ui::Key(0x435541575353ULL, [&]() {
                el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f), [&]() {
                  emitSectionText(L"Windows Sandbox", 12.f, 500, el::Tk::kColorTextSecondary);
                  renderPluginStatusTag(
                      live.sandbox_available ? ctrl->tr(L"系统已就绪", L"Installed") : ctrl->tr(L"尚未启用", L"Not Enabled"),
                      live.sandbox_available ? PluginTagTone::Success : PluginTagTone::Danger, pal);
                  if (!live.sandbox_available) {
                    el::ui::Key(0x435541454EULL, [&]() {
                      emitSectionSmallBtn(ctrl->tr(L"复制启用命令", L"Copy Enable Cmd"), el::ui::ButtonType::Default, false, [ctrl]() {
#ifdef _WIN32
                        copyUtf8ToWinClipboard("Enable-WindowsOptionalFeature -Online -FeatureName Containers-DisposableClientVM -All");
#endif
                        ctrl->showBanner(std::wstring(ctrl->tr(L"已复制管理员启用命令，请在管理员 PowerShell 运行并重启",
                                                               L"Copied admin command; run in elevated PowerShell and reboot")));
                      });
                    });
                  }
                });
              });
            }

            static const std::vector<el::ui::SelectOption> kMountsZh = {
                {L"只读映射当前工作区（推荐，安全隔离）", L"readonly"},
                {L"可读写映射当前工作区", L"readwrite"},
                {L"不映射工作区目录", L"none"},
            };
            static const std::vector<el::ui::SelectOption> kMountsEn = {
                {L"Read-only workspace mount (recommended)", L"readonly"},
                {L"Read-write workspace mount", L"readwrite"},
                {L"Do not mount workspace", L"none"},
            };
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(5.f), [&]() {
              emitSectionText(ctrl->tr(L"工作区目录映射权限", L"Workspace mount permission"), 12.5f, 500, el::Tk::kColorTextPrimary);
              el::ui::SelectProps mp;
              mp.options = ctrl->isEnglish() ? &kMountsEn : &kMountsZh;
              mp.value = utf::utf8ToWide(snap.sandbox_workspace_mount);
              mp.onChange = [on_select](std::wstring v) {
                if (on_select) on_select("sandbox_workspace_mount", utf::wideToUtf8(v));
              };
              el::ui::Select(mp, el::Mod().fillMaxWidth());
            });
            });
            });
          } else {
            el::ui::Key(0x435541524DULL, [&]() {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
              el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f).wrapItems(true), [&]() {
                emitSectionText(ctrl->tr(L"传输安全", L"Transport security"), 12.f, 500, el::Tk::kColorTextSecondary);
                renderPluginStatusTag(
                    ctrl->tr(L"AES-256-GCM 端到端加密", L"AES-256-GCM Encrypted"),
                    PluginTagTone::Success, pal);
                emitSectionText(ctrl->tr(L"双向 Nonce+HMAC 鉴权 · 零明文回退",
                                         L"Mutual Nonce+HMAC auth · No plaintext fallback"),
                                11.5f, 400, el::Tk::kColorTextSecondary);
              });
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
                emitSectionText(ctrl->tr(L"监听绑定 IPv4（可选，留空自动挑选物理局域网 IP）",
                                         L"Bind IPv4 address (optional, empty auto-selects physical LAN IP)"),
                                12.f, 500, el::Tk::kColorTextPrimary);
                el::ui::InputProps ip_in;
                ip_in.value = utf::utf8ToWide(snap.remote_bind_host);
                ip_in.placeholder = ctrl->tr(L"0.0.0.0（自动跳过 WSL/Docker/Hyper-V 虚拟网卡）",
                                             L"0.0.0.0 (auto-skip WSL/Docker/Hyper-V virtual NICs)");
                ip_in.size = el::ControlSize::Sm;
                ip_in.invalid = !bind_host_valid;
                ip_in.onChange = [on_select](std::wstring v) {
                  if (on_select) on_select("remote_bind_host", utf::wideToUtf8(v));
                };
                el::ui::Input(ip_in, el::Mod().fillMaxWidth());
                if (!bind_host_valid) {
                  emitSectionText(ctrl->tr(L"请输入合法的 IPv4 地址（如 192.168.1.10），或留空自动检测。",
                                           L"Enter a valid IPv4 address (e.g. 192.168.1.10), or leave empty to auto-detect."),
                                  11.5f, 400, el::Tk::kColorDanger, el::Mod().fillMaxWidth(), false, false);
                }
              });
              if (cua_svc) {
                el::ui::Key(0x4355415043ULL, [&]() {
                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
                    emitSectionText(ctrl->tr(L"在目标 Hyper-V VM 或远程 Windows 上运行以下配对命令：",
                                             L"Run this pairing command inside your Hyper-V VM or remote Windows:"),
                                    12.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
                    emitSectionText(utf::utf8ToWide(live.remote_pair_command), 11.5f, 400, el::Tk::kColorTextPrimary,
                                    el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_hairline, 1.f).radius(6.f).padding(8.f, 6.f),
                                    true, false);
                    el::ui::Row(el::Mod().gapSize(8.f), [&]() {
                      emitSectionSmallBtn(ctrl->tr(L"复制配对命令", L"Copy Command"), el::ui::ButtonType::Default,
                                          sandbox_draft_dirty || !bind_host_valid,
                                          [ctrl, cmd = live.remote_pair_command]() {
#ifdef _WIN32
                                            copyUtf8ToWinClipboard(cmd);
#endif
                                            ctrl->showBanner(std::wstring(ctrl->tr(L"已复制代理配对命令", L"Pairing command copied")));
                                          });
                      emitSectionSmallBtn(ctrl->tr(L"刷新 Token", L"Rotate Token"), el::ui::ButtonType::Default, false,
                                          [cua_svc]() { cua_svc->regenerateRemoteToken(); });
                    });
                  });
                });
              }
            });
            });
          }

          if (cua_svc) {
            el::ui::Key(0x4355415354ULL, [&]() {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
            auto sandbox_busy = el::ui::UseState(false);
            const bool op_busy = sandbox_busy.get() || g_sandbox_op_busy.load(std::memory_order_acquire);
            if (sandbox_draft_dirty) {
              // 独立 Key 隔离条件警告文本，避免切换时改变后续状态行的 unkeyedOrdinal 导致按钮重挂载
              el::ui::Key(0x4355414452ULL, [&]() {
                emitSectionText(
                    ctrl->tr(L"隔离沙盒配置有未保存更改，请先点击下方「保存更改」后再启动或复制配对命令。",
                             L"Sandbox settings have unsaved changes. Click Save below before starting or copying the pairing command."),
                    11.5f, 500, el::Tk::kColorWarning, el::Mod().fillMaxWidth(), false, false);
              });
            }
            el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f), [&]() {
              const auto sst = live.sandbox_state;
              const std::wstring_view st_txt =
                  (sst == plugin::CuaSandboxState::Connected)
                      ? ctrl->tr(L"已连接", L"Connected")
                      : (sst == plugin::CuaSandboxState::WaitingForAgent || sst == plugin::CuaSandboxState::Starting || op_busy
                             ? ctrl->tr(L"等待连入...", L"Waiting...")
                             : (sst == plugin::CuaSandboxState::Error ? ctrl->tr(L"异常", L"Error")
                                                                      : ctrl->tr(L"未启动", L"Stopped")));
              renderPluginStatusTag(
                  st_txt,
                  sst == plugin::CuaSandboxState::Connected
                      ? PluginTagTone::Success
                      : (sst == plugin::CuaSandboxState::Error ? PluginTagTone::Danger : PluginTagTone::Neutral),
                  pal);
              if (!live.sandbox_status_msg.empty()) {
                emitSectionText(utf::utf8ToWide(live.sandbox_status_msg), 11.5f, 400, el::Tk::kColorTextSecondary,
                                el::Mod().growWeight(1.f));
              } else {
                el::ui::Box(el::Mod().growWeight(1.f), []() {});
              }
              if (sst == plugin::CuaSandboxState::Stopped || sst == plugin::CuaSandboxState::Error) {
                el::ui::Key(0x4355414131ULL, [&]() {
                  const bool need_valid_bind = (snap.sandbox_backend == "remote_agent") && !bind_host_valid;
                  emitSectionSmallBtn(
                      snap.sandbox_backend == "remote_agent" ? ctrl->tr(L"启动监听", L"Start Listener")
                                                             : ctrl->tr(L"启动沙盒", L"Start Sandbox"),
                      el::ui::ButtonType::Primary, op_busy || sandbox_draft_dirty || need_valid_bind,
                      [ctrl, cua_svc, sandbox_busy]() mutable {
                        if (g_sandbox_op_busy.exchange(true, std::memory_order_acq_rel)) return;
                        sandbox_busy.set(true);
                        std::weak_ptr<AppController> wctrl = ctrl;
                        std::weak_ptr<plugin::CuaAccessService> wsvc = cua_svc;
                        std::string ws = ctrl->activeWorkspaceUtf8();
                        // 通过受管线程池异步启动，避免 detached 线程在应用退出时与关闭序列竞态
                        ctrl->workerPool().post([wctrl, wsvc, ws = std::move(ws), sandbox_busy]() mutable {
                          bool ok = false;
                          std::string err;
                          {
                            ResetSandboxOpBusy reset_guard;
                            if (auto s = wsvc.lock()) {
                              ok = s->startSandbox(ws, &err);
                            }
                          }
                          if (auto c = wctrl.lock()) {
                            static_cast<IUiHostBridge*>(c.get())->postUi(
                                [wctrl, sandbox_busy, ok, err = std::move(err)]() mutable {
                                  if (sandbox_busy.valid()) sandbox_busy.set(false);
                                  if (auto c2 = wctrl.lock()) {
                                    if (!ok) {
                                      if (!err.empty()) c2->showBanner(utf::utf8ToWide(err));
                                    } else {
                                      c2->openCuaPipWindow();
                                    }
                                  }
                                });
                          }
                        });
                      });
                });
              } else {
                el::ui::Key(0x4355414132ULL, [&]() {
                  el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                    emitSectionSmallBtn(ctrl->tr(L"打开画中画", L"Open PiP"), el::ui::ButtonType::Default,
                                        op_busy || live.block_preview, [ctrl]() { ctrl->openCuaPipWindow(); });
                    emitSectionSmallBtn(
                        ctrl->tr(L"停止", L"Stop"), el::ui::ButtonType::Danger, op_busy,
                        [ctrl, cua_svc, sandbox_busy]() mutable {
                          if (g_sandbox_op_busy.exchange(true, std::memory_order_acq_rel)) return;
                          sandbox_busy.set(true);
                          std::weak_ptr<AppController> wctrl = ctrl;
                          std::weak_ptr<plugin::CuaAccessService> wsvc = cua_svc;
                          // 通过受管线程池停止沙盒，避免阻塞 UI 线程及退出期悬空线程
                          ctrl->workerPool().post([wctrl, wsvc, sandbox_busy]() mutable {
                            {
                              ResetSandboxOpBusy reset_guard;
                              if (auto s = wsvc.lock()) s->stopSandbox();
                            }
                            if (auto c = wctrl.lock()) {
                              static_cast<IUiHostBridge*>(c.get())->postUi([sandbox_busy]() mutable {
                                if (sandbox_busy.valid()) sandbox_busy.set(false);
                              });
                            }
                          });
                        });
                  });
                });
              }
            });
            });
            });
          }
          });
          });
        }
      });
}

}  // namespace dsh::ui
