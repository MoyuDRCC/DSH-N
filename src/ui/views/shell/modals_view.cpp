#include "ui/views/shell/shell_views.h"

#include "agent/multi/tz_zoneinfo.h"
#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/views/chat/action_card_view.h"
#include "ui/views/inspect/inspect_views.h"
#include "ui/views/shell/crash_recovery_view.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace dsh::ui {

namespace {

struct SshTofuPromptView {
  std::wstring host_alias;
  std::wstring endpoint;
  std::wstring algorithm;
  std::wstring fingerprint;
  std::wstring fallback_raw;
};

// 从 ssh_auth 构造的提示文本提取主机地址、算法与公钥指纹，便于弹窗结构化展示
SshTofuPromptView parseSshTofuPrompt(const PendingUserQuestion& q) {
  SshTofuPromptView out;
  constexpr std::string_view kCallPfx = "ssh_hostkey_";
  if (q.call_id.starts_with(kCallPfx)) {
    out.host_alias = utf::utf8ToWide(q.call_id.substr(kCallPfx.size()));
  }
  if (q.questions.empty()) return out;

  const std::string& raw_q = q.questions.front().question;
  out.fallback_raw = utf::utf8ToWide(raw_q);
  size_t pos = 0;
  while (pos < raw_q.size()) {
    size_t nl = raw_q.find('\n', pos);
    std::string_view line = (nl == std::string::npos)
                                ? std::string_view(raw_q).substr(pos)
                                : std::string_view(raw_q).substr(pos, nl - pos);
    pos = (nl == std::string::npos) ? raw_q.size() : nl + 1;
    constexpr std::string_view kHostPfx = "首次连接远程主机 ";
    constexpr std::string_view kAlgoPfx = "算法: ";
    constexpr std::string_view kFpPfx = "公钥指纹: ";
    if (line.starts_with(kHostPfx)) out.endpoint = utf::utf8ToWide(line.substr(kHostPfx.size()));
    else if (line.starts_with(kAlgoPfx)) out.algorithm = utf::utf8ToWide(line.substr(kAlgoPfx.size()));
    else if (line.starts_with(kFpPfx)) out.fingerprint = utf::utf8ToWide(line.substr(kFpPfx.size()));
  }
  return out;
}

// SSH 主机密钥首次信任 (TOFU) 顶层安全弹窗（缓存最近快照以保证退场淡出动画无闪空）
void renderSshTofuModal(const std::shared_ptr<AppController>& ctrl) {
  auto last_view = el::ui::UseState(SshTofuPromptView{});
  auto last_seq = el::ui::UseState<uint64_t>(0);
  const auto& tofu_q = ctrl->pendingSshTofuQuestion();
  const bool is_ssh_tofu = tofu_q.has_value() && !tofu_q->questions.empty();
  if (is_ssh_tofu && last_seq.peek() != tofu_q->req_seq) {
    last_seq.mutate() = tofu_q->req_seq;
    last_view.mutate() = parseSshTofuPrompt(*tofu_q);
  }
  const SshTofuPromptView& view = last_view.peek();
  const DshPalette pal = dshPalette(ctrl->isDarkTheme());

  el::ui::DialogProps ap;
  ap.title = ctrl->tr(L"验证 SSH 主机密钥", L"Verify SSH Host Key");
  ap.width = 540.f;
  ap.titleWeight = 600;
  ap.closeOnEsc = true;
  ap.closeOnClickModal = false;
  ap.showClose = true;
  ap.onClose = [ctrl]() { ctrl->resolveSshTofuQuestion(false); };
  el::ui::Dialog(
      ap,
      [&]() {
        auto renderInfoRow = [&](std::wstring_view label, std::wstring_view value, bool mono) {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Start), [&]() {
            el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
            lf.size = 12.f;
            lf.weight = 500;
            el::ui::TextProps lp{label, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
            lp.fontSpec = &lf;
            lp.wrap = false;
            el::ui::Text(lp, el::Mod().fixedWidth(84.f));

            const el::TokenId ftok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
            el::FontSpec vf = el::Tok::font(ftok);
            vf.size = mono ? 12.f : 12.5f;
            vf.weight = mono ? 500 : 400;
            el::ui::TextProps vp{value, ftok, el::Tk::kColorTextPrimary};
            vp.fontSpec = &vf;
            vp.selectable = true;
            el::ui::Text(vp, el::Mod().growWeight(1.f));
          });
        };

        el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
          el::ui::Row(
              el::Mod()
                  .fillMaxWidth()
                  .background(pal.warning.withAlpha(ctrl->isDarkTheme() ? 0.14f : 0.10f))
                  .border(pal.warning.withAlpha(0.35f), 0.5f)
                  .radius(10.f)
                  .padding(12.f, 10.f)
                  .gapSize(8.f)
                  .alignItems(el::Align::Center),
              [&]() {
                renderDshIcon(DshIcon::ShieldPerm, 16.f, pal.warning);
                el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                tf.size = 12.5f;
                el::ui::TextProps tp{
                    ctrl->tr(L"首次连接该远程服务器，请核对下方公钥指纹后确认是否信任并写入 ~/.ssh/known_hosts。",
                             L"First connection to this SSH host. Verify its public key fingerprint before saving to ~/.ssh/known_hosts."),
                    el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                tp.fontSpec = &tf;
                el::ui::Text(tp, el::Mod().growWeight(1.f));
              });

          el::ui::Column(
              el::Mod()
                  .fillMaxWidth()
                  .background(pal.bg_subtle)
                  .border(pal.border_hairline, 0.5f)
                  .radius(12.f)
                  .padding(14.f, 12.f)
                  .gapSize(8.f),
              [&]() {
                if (!view.endpoint.empty() || !view.fingerprint.empty()) {
                  if (!view.host_alias.empty()) {
                    renderInfoRow(ctrl->tr(L"配置别名", L"Host alias"), view.host_alias, false);
                  }
                  if (!view.endpoint.empty()) {
                    renderInfoRow(ctrl->tr(L"远程地址", L"Endpoint"), view.endpoint, true);
                  }
                  if (!view.algorithm.empty()) {
                    renderInfoRow(ctrl->tr(L"密钥算法", L"Algorithm"), view.algorithm, true);
                  }
                  if (!view.fingerprint.empty()) {
                    renderInfoRow(ctrl->tr(L"公钥指纹", L"Fingerprint"), view.fingerprint, true);
                  }
                } else if (!view.fallback_raw.empty()) {
                  el::ui::TextProps raw_p{view.fallback_raw, el::Tk::kFontMono, el::Tk::kColorTextRegular};
                  raw_p.selectable = true;
                  el::ui::Text(raw_p, el::Mod().fillMaxWidth());
                }
              });
        });
      },
      is_ssh_tofu,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps deny;
          deny.label = ctrl->tr(L"拒绝", L"Reject");
          deny.type = el::ui::ButtonType::Danger;
          deny.onClick = [ctrl]() { ctrl->resolveSshTofuQuestion(false); };
          el::ui::Button(deny);

          el::ui::ButtonProps allow;
          allow.label = ctrl->tr(L"信任并连接", L"Trust & Connect");
          allow.type = el::ui::ButtonType::Primary;
          allow.onClick = [ctrl]() { ctrl->resolveSshTofuQuestion(true); };
          el::ui::Button(allow);
        });
      });
}

}  // namespace

void renderAuxModals(const std::shared_ptr<AppController>& ctrl) {
  // 1) 重命名会话弹窗（仅在弹窗打开或目标会话切换时同步初值，允许清空重输并回车提交）
  auto rename_buf = el::ui::UseState(std::wstring{});
  auto rename_synced_id = el::ui::UseState(std::string{});
  const bool rename_open = ctrl->isRenameModalOpen();
  const std::string rename_sync_key =
      !ctrl->renameModalTargetId().empty()
          ? ctrl->renameModalTargetId()
          : (!ctrl->activeSessionId().empty() ? ctrl->activeSessionId() : std::string("__open__"));
  if (rename_open && rename_synced_id.peek() != rename_sync_key) {
    rename_synced_id.set(rename_sync_key);
    rename_buf.set(ctrl->renameModalTargetTitle());
  } else if (!rename_open && (!rename_synced_id.peek().empty() || !rename_buf.peek().empty())) {
    rename_synced_id.set(std::string{});
    rename_buf.set(std::wstring{});
  }

  el::ui::DialogProps rp;
  rp.title = ctrl->tr(L"重命名会话", L"Rename session");
  rp.width = 380.f;
  rp.titleWeight = 500;
  rp.onClose = [ctrl, rename_buf, rename_synced_id]() mutable {
    rename_buf.set(L"");
    rename_synced_id.set("");
    ctrl->setRenameModalOpen(false);
  };
  el::ui::Dialog(
      rp,
      [&]() {
        el::ui::InputProps in;
        in.value = rename_buf.get();
        in.placeholder = ctrl->tr(L"输入新的会话标题…", L"Enter new session title…");
        in.autoFocus = true;
        in.selectAllOnFocus = true;
        in.onChange = [rename_buf](std::wstring v) mutable { rename_buf.set(std::move(v)); };
        in.onKeyDown = [ctrl, rename_buf, rename_synced_id](el::Event& ev) mutable -> bool {
          if (ev.vk == el::Key::kEnter) {
            const std::wstring v = rename_buf.peek();
            rename_buf.set(L"");
            rename_synced_id.set("");
            if (!v.empty()) ctrl->renameActiveSession(v);
            else ctrl->setRenameModalOpen(false);
            return true;
          }
          return false;
        };
        el::ui::Input(in, el::Mod().fillMaxWidth());
      },
      rename_open,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [ctrl, rename_buf, rename_synced_id]() mutable {
            rename_buf.set(L"");
            rename_synced_id.set("");
            ctrl->setRenameModalOpen(false);
          };
          el::ui::Button(cancel);

          el::ui::ButtonProps ok;
          ok.label = ctrl->tr(L"保存", L"Save");
          ok.type = el::ui::ButtonType::Primary;
          ok.onClick = [ctrl, rename_buf, rename_synced_id]() mutable {
            const std::wstring v = rename_buf.peek();
            rename_buf.set(L"");
            rename_synced_id.set("");
            if (!v.empty()) ctrl->renameActiveSession(v);
            else ctrl->setRenameModalOpen(false);
          };
          el::ui::Button(ok);
        });
      });

  // 3) DeepSeek 账号 PKCE 浏览器登录弹窗（提交令牌期间禁止关闭）
  const auto& acc = ctrl->accountSnapshot();
  const bool sign_in_committing = (acc.sign_in_phase == account::SignInPhase::Committing);
  const DshPalette pal = dshPalette(ctrl->isDarkTheme());
  el::ui::DialogProps sip;
  sip.title = ctrl->tr(L"开始使用 DeepSeek Harness", L"Get started with DeepSeek Harness");
  sip.width = 440.f;
  sip.titleWeight = 500;
  sip.closeOnEsc = !sign_in_committing;
  sip.closeOnClickModal = !sign_in_committing;
  sip.showClose = !sign_in_committing;
  sip.onClose = [ctrl, sign_in_committing]() {
    if (!sign_in_committing) ctrl->closeAccountSignInModal();
  };
  el::ui::Dialog(
      sip,
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center), [&]() {
            el::ui::Box(
                el::Mod()
                    .fixedWidth(40.f)
                    .fixedHeight(40.f)
                    .radius(20.f)
                    .background(pal.accent_soft)
                    .alignItems(el::Align::Center)
                    .justifyContent(el::Justify::Center),
                [&]() { renderWhaleLogo(22.f, pal.accent); });

            std::wstring status_title;
            std::wstring status_desc;
            switch (acc.sign_in_phase) {
              case account::SignInPhase::Initializing:
                status_title = std::wstring(ctrl->tr(L"正在准备登录…", L"Initializing sign in…"));
                status_desc = std::wstring(ctrl->tr(L"正在向 DeepSeek 平台申请安全授权会话", L"Requesting PKCE authorization session"));
                break;
              case account::SignInPhase::WaitingBrowser:
                status_title = std::wstring(ctrl->tr(L"等待登录", L"Waiting for sign in"));
                status_desc = std::wstring(ctrl->tr(L"请在打开的浏览器页面中完成 DeepSeek 账号授权", L"Complete authorization in your browser"));
                break;
              case account::SignInPhase::Exchanging:
              case account::SignInPhase::Committing:
                status_title = std::wstring(ctrl->tr(L"正在验证登录凭证…", L"Verifying credentials…"));
                status_desc = std::wstring(ctrl->tr(L"已收到浏览器回调，正在安全保存账号令牌", L"Exchanging authorization code and saving grant"));
                break;
              case account::SignInPhase::Expired:
                status_title = std::wstring(ctrl->tr(L"登录已超时", L"Sign-in expired"));
                status_desc = std::wstring(ctrl->tr(L"浏览器授权等待超时，请点击下方重试", L"The sign-in session timed out. Please try again."));
                break;
              case account::SignInPhase::Failed:
                status_title = std::wstring(ctrl->tr(L"登录未完成", L"Sign-in failed"));
                status_desc = std::wstring(ctrl->tr(L"无法连接平台服务或授权校验失败，请重试或配置 API Key", L"Unable to complete platform sign-in. Retry or add an API key."));
                break;
              default:
                status_title = std::wstring(ctrl->tr(L"登录 DeepSeek 账号", L"Sign in with DeepSeek"));
                status_desc = std::wstring(ctrl->tr(L"使用浏览器一键授权获取官方模型访问权限", L"Authorize in browser to access official DeepSeek models"));
                break;
            }

            el::ui::Column(el::Mod().growWeight(1.f).gapSize(3.f), [&]() {
              el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
              tf.size = 14.5f;
              tf.weight = 600;
              el::ui::TextProps tp{status_title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
              tp.fontSpec = &tf;
              el::ui::Text(tp);

              el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
              df.size = 12.5f;
              el::ui::TextProps dp{status_desc, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
              dp.fontSpec = &df;
              el::ui::Text(dp, el::Mod().fillMaxWidth());
            });
          });

          if (acc.sign_in_phase == account::SignInPhase::WaitingBrowser && !acc.authorize_url.empty()) {
            el::ui::Column(
                el::Mod()
                    .fillMaxWidth()
                    .background(pal.bg_surface)
                    .border(pal.border_card, 1.f)
                    .radius(10.f)
                    .padding(12.f, 10.f)
                    .gapSize(8.f),
                [&]() {
                  el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
                  hf.size = 12.f;
                  el::ui::TextProps hp{
                      ctrl->tr(L"没有自动打开新页面？可重新拉起浏览器或复制链接手动打开：",
                               L"Browser didn't open automatically? Open again or copy the link:"),
                      el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                  hp.fontSpec = &hf;
                  el::ui::Text(hp, el::Mod().fillMaxWidth());

                  el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                    el::ui::ButtonProps open_b;
                    open_b.label = ctrl->tr(L"打开登录页面", L"Open browser");
                    open_b.size = el::ControlSize::Sm;
                    open_b.type = el::ui::ButtonType::Primary;
                    open_b.onClick = [ctrl]() { ctrl->reopenAccountAuthorizeBrowser(); };
                    el::ui::Button(open_b);

                    el::ui::ButtonProps copy_b;
                    copy_b.label = ctrl->tr(L"复制登录链接", L"Copy sign-in link");
                    copy_b.size = el::ControlSize::Sm;
                    copy_b.onClick = [ctrl]() { ctrl->copyAccountAuthorizeLink(); };
                    el::ui::Button(copy_b);
                  });
                });
          }
        });
      },
      ctrl->isSignInModalOpen(),
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          el::ui::ButtonProps api_btn;
          api_btn.label = ctrl->tr(L"添加 API Key", L"Add API Key");
          api_btn.disabled = sign_in_committing;
          api_btn.onClick = [ctrl, sign_in_committing]() {
            if (sign_in_committing) return;
            ctrl->closeAccountSignInModal();
            ctrl->openSettings(SettingsSection::Models);
          };
          el::ui::Button(api_btn);

          if (acc.sign_in_phase == account::SignInPhase::Failed ||
              acc.sign_in_phase == account::SignInPhase::Expired ||
              acc.sign_in_phase == account::SignInPhase::Cancelled ||
              acc.sign_in_phase == account::SignInPhase::Idle) {
            el::ui::ButtonProps retry;
            retry.label = ctrl->tr(L"重试登录", L"Retry");
            retry.type = el::ui::ButtonType::Primary;
            retry.onClick = [ctrl]() { ctrl->startAccountSignIn(true); };
            el::ui::Button(retry);
          }

          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.disabled = sign_in_committing;
          cancel.onClick = [ctrl, sign_in_committing]() {
            if (!sign_in_committing) ctrl->closeAccountSignInModal();
          };
          el::ui::Button(cancel);
        });
      });

  // 5) 退出账号确认弹窗（检测是否有正在使用账号计费的活跃任务）
  el::ui::DialogProps sop;
  sop.title = ctrl->tr(L"退出登录", L"Sign out");
  sop.width = 380.f;
  sop.titleWeight = 500;
  sop.onClose = [ctrl]() { ctrl->setSignOutModalOpen(false); };
  el::ui::Dialog(
      sop,
      [&]() {
        const bool busy = ctrl->isActiveTurnUsingAccount();
        const std::wstring msg = busy
            ? std::wstring(ctrl->tr(
                  L"当前有正在运行的对话正在使用该账号计费，退出登录将立即中断当前任务。您手动添加的 API Key 仍会保留。",
                  L"A running task is currently billing this account and will be interrupted if you sign out. Manually configured API keys will be kept."))
            : std::wstring(ctrl->tr(
                  L"确定要退出当前 DeepSeek Harness 账号吗？退出后您手动配置的 API Key 仍会保留。",
                  L"Sign out of your DeepSeek Harness account? Manually configured API keys will be kept."));
        el::ui::TextProps tp{msg, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        el::ui::Text(tp, el::Mod().fillMaxWidth());
      },
      ctrl->isSignOutModalOpen(),
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [ctrl]() { ctrl->setSignOutModalOpen(false); };
          el::ui::Button(cancel);

          el::ui::ButtonProps out_btn;
          out_btn.label = ctrl->tr(L"退出登录", L"Sign out");
          out_btn.type = el::ui::ButtonType::Danger;
          out_btn.onClick = [ctrl]() { ctrl->confirmAccountSignOut(); };
          el::ui::Button(out_btn);
        });
      });

  // 6) 对话中途关闭智能体团队协作二次确认弹窗
  renderTeamDisableConfirmModal(ctrl);

  // 7) 远程 SSH 工作区目录选择模态窗
  renderSshWorkspaceModal(ctrl);

  // 8) 左侧栏编辑工作区 / 删除确认 / 停止运行并归档确认弹窗
  const auto& sm = ctrl->sidebarActionModal();
  auto ws_edit_key = el::ui::UseState(std::string{});
  auto ws_edit_name = el::ui::UseState(std::wstring{});
  auto ws_edit_dirs = el::ui::UseState(std::vector<std::string>{});
  auto ws_edit_unavailable = el::ui::UseState(std::vector<std::string>{});
  auto ws_edit_error = el::ui::UseState(std::wstring{});
  auto ws_edit_flow_open = el::ui::UseState(false);
  auto ws_edit_install_confirm = el::ui::UseState(false);
  if (sm.kind == SidebarModalKind::EditWorkspace && ws_edit_key.peek() != sm.target_key) {
    ws_edit_key.set(sm.target_key);
    ws_edit_name.set(sm.current_name);
    std::vector<std::string> dirs;
    std::vector<std::string> unavailable;
    for (const auto& d : sm.directories) {
      dirs.push_back(d.path);
      if (!d.available) unavailable.push_back(d.path);
    }
    ws_edit_dirs.set(std::move(dirs));
    ws_edit_unavailable.set(std::move(unavailable));
    ws_edit_error.set(std::wstring{});
    ws_edit_flow_open.set(false);
    ws_edit_install_confirm.set(false);
  } else if (sm.kind != SidebarModalKind::EditWorkspace && !ws_edit_key.peek().empty()) {
    ws_edit_key.set(std::string{});
    ws_edit_flow_open.set(false);
    ws_edit_install_confirm.set(false);
  }

  auto ws_folder_parts = [](const std::string& path) {
    std::filesystem::path p(utf::utf8ToWide(path));
    std::wstring parent = p.parent_path().wstring();
    std::wstring leaf = p.filename().wstring();
    if (leaf.empty()) leaf = parent;
    return std::make_pair(std::move(leaf), std::move(parent));
  };
  // 目录流结果统一入口：去重后追加到表单并清空错误；保存时仍由 saveWorkspaceEdit 校验目录有效性。
  auto ws_add_folder = [ws_edit_dirs, ws_edit_error](const std::string& picked) mutable {
    if (picked.empty()) return;
    auto next = ws_edit_dirs.peek();
    if (std::find(next.begin(), next.end(), picked) == next.end()) next.push_back(picked);
    ws_edit_dirs.set(std::move(next));
    ws_edit_error.set(std::wstring{});
  };
  // 插件占用 workspace.dialogs.directoryFlow 时只启用插件目录流；无插件/网关不可用时回退内建选择器。
  const bool directory_flow_plugin =
      sm.kind == SidebarModalKind::EditWorkspace && sm.folders_editable &&
      ctrl->uiPluginHost().seatHasEntries("workspace.dialogs.directoryFlow");
  if (directory_flow_plugin) {
    ctrl->uiPluginHost().setDirectoryFlowCallbacks(UiPluginHost::DirectoryFlowCallbacks{
        [ws_add_folder, ws_edit_flow_open, ctrl](const std::string& path) mutable {
          ws_add_folder(path);
          ws_edit_flow_open.set(false);
          ctrl->requestRecompose();
        },
        [ws_edit_flow_open, ctrl]() mutable {
          ws_edit_flow_open.set(false);
          ctrl->requestRecompose();
        },
        [ws_edit_error, ws_edit_flow_open, ctrl](const std::string& message) mutable {
          ws_edit_error.set(utf::utf8ToWide(message));
          ws_edit_flow_open.set(false);
          ctrl->requestRecompose();
        }});
    ctrl->uiPluginHost().publishDirectoryFlowOwner(ws_edit_flow_open.peek(), false);
  }

  auto ws_save_edit_impl = [ctrl, ws_edit_name, ws_edit_dirs, ws_edit_unavailable, ws_edit_error,
                            ws_edit_install_confirm](bool accept_install) mutable {
    const auto& cur = ctrl->sidebarActionModal();
    auto res = ctrl->saveWorkspaceEdit(cur.target_id, ws_edit_name.peek(), ws_edit_dirs.peek(), accept_install);
    if (res) {
      ws_edit_install_confirm.set(false);
      ctrl->closeSidebarActionModal();
      return;
    }
    const std::string& code = res.error().code;
    // 新加入的文件夹在安装目录内：先弹确认，带 acceptInstallationDirectory 重试才写入。
    if (code == "workspace/installation-directory" && !accept_install) {
      ws_edit_install_confirm.set(true);
      ws_edit_error.set(std::wstring{});
      ctrl->requestRecompose();
      return;
    }
    std::wstring msg;
    if (code == "environment-resources-invalid") {
      const auto& dirs = ws_edit_dirs.peek();
      const auto& unavailable = ws_edit_unavailable.peek();
      bool any_unavailable = false;
      for (const auto& path : dirs) {
        if (std::find(unavailable.begin(), unavailable.end(), path) != unavailable.end()) {
          any_unavailable = true;
          break;
        }
      }
      msg = any_unavailable ? std::wstring(ctrl->tr(L"请先移除或更换不可用的文件夹", L"Remove or replace the unavailable folders first"))
                            : std::wstring(ctrl->tr(L"文件夹列表无效：请确认每个目录都存在且不重复",
                                                    L"The folder list is not valid: every folder must exist and be listed once"));
      ws_edit_unavailable.set(ctrl->unavailableWorkspaceFolders(dirs));
    } else if (code == "workspace-not-found" || code == "environment-not-found") {
      msg = std::wstring(ctrl->tr(L"工作区或环境已不存在", L"The workspace or its environment no longer exists"));
    } else {
      msg = utf::utf8ToWide(res.error().message);
    }
    ws_edit_error.set(std::move(msg));
    ctrl->requestRecompose();
  };
  auto ws_save_edit = [ws_save_edit_impl]() mutable { ws_save_edit_impl(false); };

  el::ui::DialogProps wep;
  wep.title = ctrl->tr(L"编辑工作区", L"Edit workspace");
  wep.width = 480.f;
  wep.titleWeight = 500;
  wep.onClose = [ctrl]() { ctrl->closeSidebarActionModal(); };
  el::ui::Dialog(
      wep,
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
          const std::wstring name_now = ws_edit_name.get();
          el::ui::InputProps in;
          in.value = name_now;
          in.placeholder = ctrl->tr(L"输入工作区显示名称…", L"Enter workspace name…");
          in.autoFocus = true;
          in.selectAllOnFocus = true;
          in.onChange = [ws_edit_name, ws_edit_error](std::wstring v) mutable {
            ws_edit_name.set(std::move(v));
            ws_edit_error.set(std::wstring{});
          };
          in.onKeyDown = [ws_save_edit](el::Event& ev) mutable -> bool {
            if (ev.vk == el::Key::kEnter) {
              ws_save_edit();
              return true;
            }
            return false;
          };
          el::ui::Input(in, el::Mod().fillMaxWidth());

          el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
          lf.size = 12.f;
          el::ui::TextProps lp{ctrl->tr(L"文件夹", L"Folders"), el::Tk::kFontBase, el::Tk::kColorTextSecondary};
          lp.fontSpec = &lf;
          el::ui::Text(lp);

          const auto dirs = ws_edit_dirs.get();
          const auto unavailable = ws_edit_unavailable.get();
          if (dirs.empty() && !sm.directories.empty()) {
            el::ui::Text(el::ui::TextProps{utf::utf8ToWide(sm.directories.front().path), el::Tk::kFontBase,
                                           el::Tk::kColorTextSecondary},
                         el::Mod().fillMaxWidth());
          }
          for (size_t i = 0; i < dirs.size(); ++i) {
            const std::string& path = dirs[i];
            const bool missing = std::find(unavailable.begin(), unavailable.end(), path) != unavailable.end();
            auto [leaf, parent] = ws_folder_parts(path);
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
              renderDshIcon(missing ? DshIcon::WarningTriangle : DshIcon::FolderClosed, 14.f,
                            missing ? pal.warning : pal.text_secondary);
              el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
              nf.size = 13.f;
              el::ui::TextProps np{leaf, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
              np.fontSpec = &nf;
              np.maxLines = 1;
              np.ellipsis = true;
              el::ui::Text(np, el::Mod().growWeight(1.f));
              if (missing) {
                el::ui::TextProps mtp{ctrl->tr(L"不可用", L"Unavailable"), el::Tk::kFontBase, el::Tk::kColorDanger};
                mtp.fontSpec = &nf;
                el::ui::Text(mtp);
              } else if (!parent.empty()) {
                el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
                pf.size = 12.f;
                el::ui::TextProps ptp{parent, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                ptp.fontSpec = &pf;
                ptp.maxLines = 1;
                ptp.ellipsis = true;
                el::ui::Text(ptp, el::Mod().growWeight(1.f));
              }
              if (i == 0 && dirs.size() > 1) {
                el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                tf.size = 11.5f;
                el::ui::TextProps tag{ctrl->tr(L"主目录", L"Main"), el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                tag.fontSpec = &tf;
                el::ui::Text(tag, el::Mod().padding(5.f, 1.f).background(pal.bg_subtle).radius(4.f));
              }
              if (sm.folders_editable) {
                if (i > 0) {
                  el::ui::ButtonProps main_btn;
                  main_btn.label = ctrl->tr(L"设为主目录", L"Set as main");
                  main_btn.disabled = missing;
                  main_btn.onClick = [ws_edit_dirs, path, ws_edit_error]() mutable {
                    auto next = ws_edit_dirs.peek();
                    next.erase(std::remove(next.begin(), next.end(), path), next.end());
                    next.insert(next.begin(), path);
                    ws_edit_dirs.set(std::move(next));
                    ws_edit_error.set(std::wstring{});
                  };
                  el::ui::Button(main_btn);
                }
                if (dirs.size() > 1) {
                  el::ui::ButtonProps rm_btn;
                  rm_btn.label = ctrl->tr(L"移除", L"Remove");
                  rm_btn.onClick = [ws_edit_dirs, path, ws_edit_error]() mutable {
                    auto next = ws_edit_dirs.peek();
                    next.erase(std::remove(next.begin(), next.end(), path), next.end());
                    ws_edit_dirs.set(std::move(next));
                    ws_edit_error.set(std::wstring{});
                  };
                  el::ui::Button(rm_btn);
                }
              }
            });
          }
          if (sm.folders_editable) {
            el::ui::ButtonProps add_btn;
            add_btn.label = ctrl->tr(L"添加文件夹", L"Add folder");
            add_btn.disabled = directory_flow_plugin && ws_edit_flow_open.peek();
            add_btn.onClick = [ctrl, ws_add_folder, ws_edit_error, ws_edit_flow_open, directory_flow_plugin, initial = dirs.empty() ? std::string{} : dirs.front()]() mutable {
              if (directory_flow_plugin) {
                // 插件目录流接管：宿主只翻 open 并渲染座位，不再打开内建目录选择器。
                ws_edit_flow_open.set(true);
                ws_edit_error.set(std::wstring{});
                ctrl->requestRecompose();
                return;
              }
              el::ui::FileDialogOptions opt;
              opt.mode = el::ui::FileDialogMode::OpenDirectory;
              opt.multiple = false;
              opt.title = ctrl->tr(L"添加工作区文件夹", L"Add Workspace Folder");
              if (!initial.empty()) opt.initialDir = std::filesystem::path(utf::utf8ToWide(initial));
              auto chosen = el::ui::showFileDialog(opt);
              if (chosen.empty() || chosen.front().empty()) return;
              ws_add_folder(utf::wideToUtf8(chosen.front()));
              ctrl->requestRecompose();
            };
            el::ui::Button(add_btn);
            el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
            hf.size = 11.5f;
            el::ui::TextProps hint{ctrl->tr(L"主目录是新建会话的起点；其余文件夹作为会话的附加目录。",
                                            L"The main folder is where new sessions start; the other folders are added to the session's environment."),
                                   el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
            hint.fontSpec = &hf;
            el::ui::Text(hint, el::Mod().fillMaxWidth());
          } else {
            el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
            hf.size = 11.5f;
            el::ui::TextProps hint{ctrl->tr(L"远程工作区的文件夹只能查看，无法在此修改。",
                                            L"Folders of a remote workspace are read-only here."),
                                   el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
            hint.fontSpec = &hf;
            el::ui::Text(hint, el::Mod().fillMaxWidth());
          }
          if (!ws_edit_error.get().empty()) {
            el::ui::Text(el::ui::TextProps{ws_edit_error.get(), el::Tk::kFontBase, el::Tk::kColorDanger},
                         el::Mod().fillMaxWidth());
          }
          if (sm.folders_editable && directory_flow_plugin && ws_edit_flow_open.peek()) {
            ctrl->uiPluginHost().renderSeat(pal, "workspace.dialogs.directoryFlow", 36.f);
          }
        });
      },
      sm.kind == SidebarModalKind::EditWorkspace,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [ctrl]() { ctrl->closeSidebarActionModal(); };
          el::ui::Button(cancel);

          el::ui::ButtonProps ok;
          ok.label = ctrl->tr(L"保存", L"Save");
          ok.type = el::ui::ButtonType::Primary;
          ok.onClick = [ws_save_edit]() mutable { ws_save_edit(); };
          el::ui::Button(ok);
        });
      });

  // 编辑工作区保存被安装目录守卫拒绝时确认；仅“仍要添加”带接受标记重试，取消不增写任何文件夹。
  el::ui::DialogProps wicp;
  wicp.title = ctrl->tr(L"建议添加其他位置的文件夹", L"Consider a folder in another location");
  wicp.width = 440.f;
  wicp.titleWeight = 500;
  wicp.onClose = [ws_edit_install_confirm]() { ws_edit_install_confirm.set(false); };
  el::ui::Dialog(
      wicp,
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
          el::ui::Text(
              el::ui::TextProps{ctrl->tr(
                  L"所选文件夹位于 DSH 安装目录内。更新 DSH 时会替换整个安装目录，保存在其中的文件可能会丢失。",
                  L"The selected folder is inside the DSH installation directory. Updating DSH replaces the whole installation directory, so files saved here may be lost."),
                  el::Tk::kFontBase, el::Tk::kColorTextPrimary},
              el::Mod().fillMaxWidth());
        });
      },
      sm.kind == SidebarModalKind::EditWorkspace && ws_edit_install_confirm.get(),
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps back;
          back.label = ctrl->tr(L"取消", L"Cancel");
          back.type = el::ui::ButtonType::Default;
          back.onClick = [ws_edit_install_confirm]() { ws_edit_install_confirm.set(false); };
          el::ui::Button(back);

          el::ui::ButtonProps add;
          add.label = ctrl->tr(L"仍要添加", L"Add anyway");
          add.type = el::ui::ButtonType::Primary;
          add.onClick = [ws_edit_install_confirm, ws_save_edit_impl]() mutable {
            ws_edit_install_confirm.set(false);
            ws_save_edit_impl(true);
          };
          el::ui::Button(add);
        });
      });

  el::ui::DialogProps wdp;
  wdp.title = ctrl->tr(L"删除工作区", L"Remove workspace");
  wdp.width = 380.f;
  wdp.titleWeight = 500;
  wdp.onClose = [ctrl]() { ctrl->closeSidebarActionModal(); };
  el::ui::Dialog(
      wdp,
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
          const std::wstring msg =
              ctrl->isEnglish()
                  ? (L"Remove \"" + sm.current_name +
                     L"\" from the workspace list. Your folder and session history will be kept, and its sessions will appear under \"Ungrouped\".")
                  : (L"将把“" + sm.current_name +
                     L"”从工作区列表中移除。文件夹与会话记录会保留，其会话将显示在“未分组”下。");
          el::ui::Text(el::ui::TextProps{msg, el::Tk::kFontBase, el::Tk::kColorTextPrimary},
                       el::Mod().fillMaxWidth());
          if (!sm.detail.empty()) {
            el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
            df.size = 12.f;
            el::ui::TextProps dp{sm.detail, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            dp.fontSpec = &df;
            el::ui::Text(dp, el::Mod().fillMaxWidth());
          }
        });
      },
      sm.kind == SidebarModalKind::DeleteWorkspace,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [ctrl]() { ctrl->closeSidebarActionModal(); };
          el::ui::Button(cancel);

          el::ui::ButtonProps del;
          del.label = ctrl->tr(L"删除工作区", L"Remove");
          del.type = el::ui::ButtonType::Danger;
          del.onClick = [ctrl]() { ctrl->confirmDeleteWorkspace(); };
          el::ui::Button(del);
        });
      });

  el::ui::DialogProps cap;
  cap.title = ctrl->tr(L"停止并归档会话", L"Stop and archive session");
  cap.width = 400.f;
  cap.titleWeight = 500;
  cap.onClose = [ctrl]() { ctrl->closeSidebarActionModal(); };
  el::ui::Dialog(
      cap,
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
          const bool has_run = sm.has_running;
          const bool has_sched = !sm.active_schedule_titles.empty();
          std::wstring msg;
          if (has_run && has_sched) {
            msg = ctrl->isEnglish()
                      ? (L"Session \"" + sm.current_name +
                         L"\" is currently running and has active automations. Stop them, remove these automations, and archive this session?")
                      : (L"会话「" + sm.current_name +
                         L"」正在运行且关联了已开启的自动化任务。归档前将停止当前任务并移除这些自动化任务，确定继续吗？");
          } else if (has_sched) {
            msg = ctrl->isEnglish()
                      ? (L"Session \"" + sm.current_name +
                         L"\" has active automations targeting it. Archiving will stop and remove these automations. Continue?")
                      : (L"会话「" + sm.current_name +
                         L"」关联了以下已开启的自动化任务，归档前将停止并移除它们，确定继续吗？");
          } else {
            msg = ctrl->isEnglish()
                      ? (L"Session \"" + sm.current_name +
                         L"\" is currently running. Stop the active turn and archive this session?")
                      : (L"会话「" + sm.current_name +
                         L"」正在运行中。归档前将先停止当前任务，确定继续吗？");
          }
          el::ui::Text(el::ui::TextProps{msg, el::Tk::kFontBase, el::Tk::kColorTextPrimary},
                       el::Mod().fillMaxWidth());
          if (has_sched) {
            el::ui::Column(
                el::Mod()
                    .fillMaxWidth()
                    .padding(10.f, 8.f)
                    .gapSize(4.f)
                    .background(pal.bg_module_platform)
                    .radius(8.f),
                [&]() {
                  const size_t show_n = std::min<size_t>(sm.active_schedule_titles.size(), 4u);
                  for (size_t i = 0; i < show_n; ++i) {
                    el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                      renderDshIcon(DshIcon::CalendarClock, 12.f, pal.text_secondary);
                      el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                      tf.size = 12.f;
                      el::ui::TextProps tp{sm.active_schedule_titles[i], el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                      tp.fontSpec = &tf;
                      tp.maxLines = 1;
                      tp.ellipsis = true;
                      el::ui::Text(tp, el::Mod().growWeight(1.f));
                    });
                  }
                  if (sm.active_schedule_titles.size() > show_n) {
                    const size_t more = sm.active_schedule_titles.size() - show_n;
                    el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                    mf.size = 11.5f;
                    const std::wstring more_s =
                        ctrl->isEnglish() ? (L"and " + std::to_wstring(more) + L" more")
                                          : (L"另有 " + std::to_wstring(more) + L" 个自动化任务");
                    el::ui::TextProps mp{more_s, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                    mp.fontSpec = &mf;
                    el::ui::Text(mp);
                  }
                });
          }
        });
      },
      sm.kind == SidebarModalKind::ConfirmStopArchive,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [ctrl]() { ctrl->closeSidebarActionModal(); };
          el::ui::Button(cancel);

          el::ui::ButtonProps stop_arch;
          stop_arch.label = ctrl->tr(L"停止并归档", L"Stop & Archive");
          stop_arch.type = el::ui::ButtonType::Danger;
          stop_arch.onClick = [ctrl]() { ctrl->confirmStopAndArchiveSession(); };
          el::ui::Button(stop_arch);
        });
      });

  el::ui::DialogProps ddp;
  ddp.title = ctrl->tr(L"永久删除会话", L"Delete session permanently");
  ddp.width = 420.f;
  ddp.titleWeight = 500;
  ddp.onClose = [ctrl]() { ctrl->closeSidebarActionModal(); };
  el::ui::Dialog(
      ddp,
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
          const bool has_run = sm.has_running;
          const bool has_sched = !sm.active_schedule_titles.empty();
          std::wstring msg;
          if (ctrl->isEnglish()) {
            msg = L"Permanently delete \"" + sm.current_name +
                  L"\" and its subagent or side-chat histories? This cannot be undone.";
            if (has_run && has_sched) {
              msg += L" The running turn will be stopped and its active automations removed.";
            } else if (has_run) {
              msg += L" The running turn will be stopped first.";
            } else if (has_sched) {
              msg += L" Its active automations will be removed.";
            }
          } else {
            msg = L"将永久删除「" + sm.current_name +
                  L"」及其子代理、侧边对话的历史记录，且无法恢复。";
            if (has_run && has_sched) {
              msg += L"运行中的任务会被停止，相关自动化任务也会被移除。";
            } else if (has_run) {
              msg += L"运行中的任务会先被停止。";
            } else if (has_sched) {
              msg += L"关联的自动化任务也会被移除。";
            }
          }
          el::ui::Text(el::ui::TextProps{msg, el::Tk::kFontBase, el::Tk::kColorTextPrimary},
                       el::Mod().fillMaxWidth());
          if (has_sched) {
            el::ui::Column(
                el::Mod()
                    .fillMaxWidth()
                    .padding(10.f, 8.f)
                    .gapSize(4.f)
                    .background(pal.bg_module_platform)
                    .radius(8.f),
                [&]() {
                  const size_t show_n = std::min<size_t>(sm.active_schedule_titles.size(), 4u);
                  for (size_t i = 0; i < show_n; ++i) {
                    el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                      renderDshIcon(DshIcon::CalendarClock, 12.f, pal.text_secondary);
                      el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                      tf.size = 12.f;
                      el::ui::TextProps tp{sm.active_schedule_titles[i], el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                      tp.fontSpec = &tf;
                      tp.maxLines = 1;
                      tp.ellipsis = true;
                      el::ui::Text(tp, el::Mod().growWeight(1.f));
                    });
                  }
                  if (sm.active_schedule_titles.size() > show_n) {
                    const size_t more = sm.active_schedule_titles.size() - show_n;
                    el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                    mf.size = 11.5f;
                    const std::wstring more_s =
                        ctrl->isEnglish() ? (L"and " + std::to_wstring(more) + L" more")
                                          : (L"另有 " + std::to_wstring(more) + L" 个自动化任务");
                    el::ui::TextProps mp{more_s, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                    mp.fontSpec = &mf;
                    el::ui::Text(mp);
                  }
                });
          }
        });
      },
      sm.kind == SidebarModalKind::ConfirmDeleteSession,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [ctrl]() { ctrl->closeSidebarActionModal(); };
          el::ui::Button(cancel);

          el::ui::ButtonProps del;
          del.label = ctrl->tr(L"永久删除", L"Delete permanently");
          del.type = el::ui::ButtonType::Danger;
          del.onClick = [ctrl]() { ctrl->confirmDeleteSession(); };
          el::ui::Button(del);
        });
      });

  // 8.1) 新增工作区所选目录位于安装目录内：确认后带接受标记重试，重新选择则重开目录流。
  el::ui::DialogProps idp;
  idp.title = ctrl->tr(L"建议在其他位置添加工作区", L"Consider another location for this workspace");
  idp.width = 440.f;
  idp.titleWeight = 500;
  idp.onClose = [ctrl]() { ctrl->closeSidebarActionModal(); };
  el::ui::Dialog(
      idp,
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
          el::ui::Text(
              el::ui::TextProps{ctrl->tr(
                  L"所选文件夹位于 DSH 安装目录内。更新 DSH 时会替换整个安装目录，保存在其中的文件可能会丢失。",
                  L"The selected folder is inside the DSH installation directory. Updating DSH replaces the whole installation directory, so files saved here may be lost."),
                  el::Tk::kFontBase, el::Tk::kColorTextPrimary},
              el::Mod().fillMaxWidth());
          if (!sm.detail.empty()) {
            el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
            df.size = 12.f;
            el::ui::TextProps dp{sm.detail, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            dp.fontSpec = &df;
            dp.maxLines = 2;
            dp.ellipsis = true;
            el::ui::Text(dp, el::Mod().fillMaxWidth());
          }
        });
      },
      sm.kind == SidebarModalKind::ConfirmInstallationDirectory,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps again;
          again.label = ctrl->tr(L"重新选择", L"Choose again");
          again.type = el::ui::ButtonType::Default;
          again.onClick = [ctrl]() { ctrl->chooseAgainInstallationDirectory(); };
          el::ui::Button(again);

          el::ui::ButtonProps add;
          add.label = ctrl->tr(L"仍要添加", L"Add anyway");
          add.type = el::ui::ButtonType::Primary;
          add.onClick = [ctrl]() { ctrl->confirmInstallationDirectory(); };
          el::ui::Button(add);
        });
      });

  // 8) 轮次回答点赞/点踩反馈弹窗（顶层渲染，避免嵌套在 VirtualList 行内）
  renderTurnFeedbackDialog(ctrl, pal);

  // 8.5) 托盘退出活跃任务确认弹窗
  el::ui::DialogProps qdp;
  qdp.title = ctrl->tr(L"退出 DeepSeek Harness？", L"Quit DeepSeek Harness?");
  qdp.width = 380.f;
  qdp.titleWeight = 500;
  qdp.onClose = [ctrl]() { ctrl->cancelAppQuit(); };
  el::ui::Dialog(
      qdp,
      [&]() {
        const bool has_active = ctrl->quitConfirmHasActiveTasks();
        const bool has_sched = ctrl->quitConfirmHasScheduledTasks();
        std::wstring_view msg = ctrl->tr(
            L"当前有正在运行中的任务，退出将会中断它们。确定要退出吗？",
            L"Active tasks are running. Quitting will interrupt them. Are you sure?");
        if (has_active && has_sched) {
          msg = ctrl->tr(
              L"当前有正在运行中的对话任务和已启用的自动化定时任务，退出将会中断运行并停止调度。确定要退出吗？",
              L"Active tasks and scheduled automations are running. Quitting will interrupt them and stop scheduling. Are you sure?");
        } else if (!has_active && has_sched) {
          msg = ctrl->tr(
              L"当前有已启用的自动化定时任务，应用退出后将无法按计划运行。确定要退出吗？",
              L"Scheduled automations are enabled and will not run after quitting. Are you sure?");
        }
        el::ui::Text(el::ui::TextProps{msg, el::Tk::kFontBase, el::Tk::kColorTextPrimary},
                     el::Mod().fillMaxWidth());
      },
      ctrl->isQuitConfirmModalOpen(),
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [ctrl]() { ctrl->cancelAppQuit(); };
          el::ui::Button(cancel);

          el::ui::ButtonProps quit_btn;
          quit_btn.label = ctrl->tr(L"退出", L"Quit");
          quit_btn.type = el::ui::ButtonType::Danger;
          quit_btn.onClick = [ctrl]() { ctrl->confirmAppQuit(); };
          el::ui::Button(quit_btn);
        });
      });

  // 8.6) 语音输入首次启用引导弹窗（说明麦克风使用、按钮/Esc/失焦取消与 120s 上限）
  el::ui::Key(0x564F4943u, [&]() {
    el::ui::DialogProps vdp;
    vdp.title = ctrl->tr(L"已启用语音输入", L"Voice input enabled");
    vdp.width = 440.f;
    vdp.titleWeight = 500;
    vdp.onClose = [ctrl]() { ctrl->dismissVoiceOnboardingModal(); };
    el::ui::Dialog(
        vdp,
        [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
            el::ui::Text(
                el::ui::TextProps{
                    ctrl->tr(L"现在可以通过麦克风将语音直接转写并插入对话输入框：",
                             L"You can now dictate directly into the composer using your microphone:"),
                    el::Tk::kFontBase, el::Tk::kColorTextPrimary},
                el::Mod().fillMaxWidth());
            el::ui::Column(
                el::Mod()
                    .fillMaxWidth()
                    .background(pal.bg_subtle)
                    .border(pal.border_hairline, 1.f)
                    .radius(10.f)
                    .padding(12.f, 10.f)
                    .gapSize(8.f),
                [&]() {
                  auto emitGuideItem = [&](std::wstring_view heading, std::wstring_view desc) {
                    el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                      el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
                      hf.size = 12.5f;
                      hf.weight = 600;
                      el::ui::TextProps htp{heading, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                      htp.fontSpec = &hf;
                      el::ui::Text(htp, el::Mod().fillMaxWidth());

                      el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                      df.size = 12.f;
                      el::ui::TextProps dtp{desc, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                      dtp.fontSpec = &df;
                      el::ui::Text(dtp, el::Mod().fillMaxWidth());
                    });
                  };
                  emitGuideItem(
                      ctrl->tr(L"麦克风使用与设备选择", L"Microphone access & device"),
                      ctrl->tr(L"录音时使用当前选定的系统麦克风，可在「语音输入」插件设置中切换设备并实时试麦。",
                               L"Captures audio from your selected microphone. Switch devices and test live levels in Voice input settings."));
                  emitGuideItem(
                      ctrl->tr(L"按钮录音与快捷取消", L"Recording & cancellation"),
                      ctrl->tr(L"点击输入框右侧麦克风按钮开始录音，点击停止将转写文本插在光标处；按 Esc 或切出窗口自动取消。",
                               L"Click the composer microphone button to start, click stop to transcribe at the cursor, or press Esc / switch windows to cancel."));
                  emitGuideItem(
                      ctrl->tr(L"单次 120 秒时长上限", L"120-second recording limit"),
                      ctrl->tr(L"单次连续录音最长 120 秒，达到上限后将自动结束并提交转写。",
                               L"Each recording is capped at 120 seconds and automatically submits for transcription when reached."));
                });
          });
        },
        ctrl->isVoiceOnboardingModalOpen(),
        [&]() {
          el::ui::ButtonProps ok_btn;
          ok_btn.label = ctrl->tr(L"我知道了", L"Got it");
          ok_btn.type = el::ui::ButtonType::Primary;
          ok_btn.onClick = [ctrl]() { ctrl->dismissVoiceOnboardingModal(); };
          el::ui::Button(ok_btn);
        });
  });

  // 9) SSH 主机密钥首次信任 (TOFU) 安全弹窗（置于末尾，确保始终覆盖设置窗口、SSH 工作区弹窗及所有页面）
  renderSshTofuModal(ctrl);
}

// 致命故障恢复面板：错误摘要 + 详情 + 退出/重启/禁用第三方插件并重启/获取诊断报告。
void renderCrashRecoveryPanel(const CrashRecoveryPanelModel& initial_model,
                              CrashRecoveryActionHandler on_action) {
  // 视图模型放在本视图的状态槽位：同一窗口内 state.set 只触发重组，不重建 el::App/窗口。
  const el::State<CrashRecoveryPanelModel> panel_state =
      el::ui::UseState<CrashRecoveryPanelModel>(initial_model);
  const CrashRecoveryPanelModel& model = panel_state.get();
  const DshPalette pal = dshPalette(el::Theme::current().dark());
  const std::function<void(CrashRecoveryAction)> choose =
      [on_action, panel_state](CrashRecoveryAction action) {
        if (!on_action) return;
        if (auto next = on_action(action); next.has_value()) panel_state.set(std::move(*next));
      };

  el::ui::DialogProps dp;
  dp.title = model.title;
  dp.width = 640.f;
  dp.titleWeight = 600;
  dp.showClose = false;
  dp.closeOnClickModal = false;
  dp.closeOnEsc = true;
  dp.onClose = [choose]() { choose(CrashRecoveryAction::Exit); };  // cancelId=0：Esc/关窗等同退出

  el::ui::Stack(el::Mod().fillMaxSize().background(pal.bg_canvas), [&]() {
    el::ui::Dialog(
        dp,
        [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f).alignItems(el::Align::Start), [&]() {
              renderDshIcon(DshIcon::WarningTriangle, 20.f, pal.danger);
              el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
              mf.size = 14.5f;
              mf.weight = 600;
              el::ui::TextProps mp{model.message, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
              mp.fontSpec = &mf;
              mp.selectable = true;
              el::ui::Text(mp, el::Mod().growWeight(1.f));
            });
            // detail 已限制为 1200 个 UTF-16 单元、尾部最多 8 行；超长时 Dialog 正文区内部滚动。
            el::ui::Column(el::Mod()
                               .fillMaxWidth()
                               .background(pal.bg_subtle)
                               .border(pal.border_hairline, 1.f)
                               .radius(10.f)
                               .padding(12.f, 10.f),
                           [&]() {
                             el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                             df.size = 12.5f;
                             el::ui::TextProps detail_props{model.detail, el::Tk::kFontBase,
                                                            el::Tk::kColorTextSecondary};
                             detail_props.fontSpec = &df;
                             detail_props.selectable = true;
                             el::ui::Text(detail_props, el::Mod().fillMaxWidth());
                           });
          });
        },
        true,
        [&]() {
          // 按钮顺序与默认按钮由调用方按失败类型给出（凭据恢复以重置/重试为首选）。
          for (const auto& spec : model.buttons) {
            el::ui::ButtonProps button;
            button.label = spec.label;
            if (spec.primary) button.type = el::ui::ButtonType::Primary;
            button.onClick = [choose, action = spec.action]() { choose(action); };
            el::ui::Button(button);
          }
        });
  });
}

}  // namespace dsh::ui
